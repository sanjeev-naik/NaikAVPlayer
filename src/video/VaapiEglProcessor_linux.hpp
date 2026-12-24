#pragma once

#ifdef __linux__

#include <SDL3/SDL.h>

extern "C" {
#include <libavutil/frame.h>
}

#include "video/ColorAdjust.hpp"
#include "video/ToneMapper.hpp"

#if defined(__has_include) && \
    __has_include(<EGL/egl.h>) && __has_include(<EGL/eglext.h>) && \
    __has_include(<GL/gl.h>) && __has_include(<GL/glext.h>) && \
    __has_include(<libdrm/drm_fourcc.h>)

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <dlfcn.h>
#include <libdrm/drm_fourcc.h>
#include <unistd.h>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <unordered_map>
#include <vector>

namespace naikav::video {

struct VaapiRenderParams {
    HdrTransfer hdrTransfer = HdrTransfer::None;
    float srcPeakNits = 1000.0f;
    float dstPeakNits = 100.0f;
    ColorAdjustSettings colorAdjust{};
};

// Linux-only zero-copy VA-API -> DRM_PRIME -> EGL_LINUX_DMA_BUF_EXT -> OpenGL
// video processor. Mirrors Windows' D3D11VideoProcessor: keeps decoded
// VASurfaces in VRAM (skipping av_hwframe_transfer_data() GPU->CPU readback),
// samples Y + UV planes directly as GL textures, and executes YUV->RGB,
// HDR PQ/HLG BT.2390 tone mapping, and color adjustments on the GPU.
//
// Preferred export path uses libva's vaExportSurfaceHandle(DRM_PRIME_2) via
// runtime dlopen so VCS decode -> RCS render sync happens asynchronously via
// kernel DMA-BUF fences rather than blocking the CPU inside vaSyncSurface().
class VaapiEglProcessor {
public:
    VaapiEglProcessor() = default;
    ~VaapiEglProcessor() { shutdown(); }

    VaapiEglProcessor(const VaapiEglProcessor&) = delete;
    VaapiEglProcessor& operator=(const VaapiEglProcessor&) = delete;

    bool isReady() const { return m_ready; }
    bool hasCachedFrame() const { return m_cachedValid; }
    int cachedWidth() const { return m_cachedWidth; }
    int cachedHeight() const { return m_cachedHeight; }
    bool cachedIs10Bit() const { return m_cachedIs10Bit; }

    bool init(SDL_Renderer* renderer) {
        shutdown();
        if (!renderer) {
            return false;
        }
        const char* rname = SDL_GetRendererName(renderer);
        if (!rname ||
            (std::strcmp(rname, "opengl") != 0 &&
             std::strcmp(rname, "opengles2") != 0)) {
            return false;
        }
        m_isGles = (std::strcmp(rname, "opengles2") == 0);

        m_eglDisplay = reinterpret_cast<EGLDisplay>(SDL_EGL_GetCurrentDisplay());
        if (!m_eglDisplay || m_eglDisplay == EGL_NO_DISPLAY) {
            return false;
        }

        if (!loadEglProc(m_eglQueryString, "eglQueryString") ||
            !loadEglProc(m_eglGetError, "eglGetError")) {
            return false;
        }
        const char* eglExts = m_eglQueryString(m_eglDisplay, EGL_EXTENSIONS);
        if (!eglExts || std::strstr(eglExts, "EGL_EXT_image_dma_buf_import") == nullptr) {
            return false;
        }
        m_hasModifiers =
            (std::strstr(eglExts, "EGL_EXT_image_dma_buf_import_modifiers") != nullptr);

        if (!loadProcs()) {
            return false;
        }
        if (!createGlResources()) {
            shutdown();
            return false;
        }

        initLibVaExport();
        m_ready = true;
        std::cout << "[VAAPI-EGL] Zero-copy DMA-BUF OpenGL processor initialized"
                  << " (modifiers=" << (m_hasModifiers ? "on" : "off")
                  << ", async_export=" << (m_vaExportSurfaceHandle ? "on" : "off")
                  << ")" << std::endl;
        return true;
    }

    void clearImageCache() {
        for (auto& kv : m_imageCache) {
            for (int i = 0; i < 2; ++i) {
                if (kv.second.images[i] != EGL_NO_IMAGE_KHR && m_eglDestroyImageKHR) {
                    m_eglDestroyImageKHR(m_eglDisplay, kv.second.images[i]);
                }
            }
        }
        m_imageCache.clear();
        m_cacheFramesCtx = nullptr;
        m_cacheWidth = 0;
        m_cacheHeight = 0;
    }

    void clearCachedFrame() {
        if (m_cachedVaFrame) {
            av_frame_free(&m_cachedVaFrame);
        }
        m_cachedValid = false;
        m_cachedWidth = 0;
        m_cachedHeight = 0;
        m_cachedIs10Bit = false;
    }

    void shutdown() {
        clearCachedFrame();
        clearImageCache();
        if (m_ready || m_program || m_vbo || m_tex[0] || m_tex[1]) {
            if (m_tex[0] || m_tex[1]) {
                if (m_glDeleteTextures) {
                    m_glDeleteTextures(2, m_tex);
                }
                m_tex[0] = m_tex[1] = 0;
            }
            if (m_vbo && m_glDeleteBuffers) {
                m_glDeleteBuffers(1, &m_vbo);
                m_vbo = 0;
            }
            if (m_program && m_glDeleteProgram) {
                m_glDeleteProgram(m_program);
                m_program = 0;
            }
        }
        m_eglDisplay = EGL_NO_DISPLAY;
        m_ready = false;
    }

    bool setFrame(const AVFrame* vaapiFrame, const VaapiRenderParams& params) {
        if (!m_ready || !vaapiFrame ||
            vaapiFrame->format != AV_PIX_FMT_VAAPI ||
            !vaapiFrame->hw_frames_ctx) {
            return false;
        }

        // Invalidate per-surface EGLImage cache if the FFmpeg hw_frames_ctx or
        // frame dimensions changed (e.g. new file or seek-induced reopen).
        const void* framesCtxKey = vaapiFrame->hw_frames_ctx->data;
        if (framesCtxKey != m_cacheFramesCtx ||
            vaapiFrame->width != m_cacheWidth ||
            vaapiFrame->height != m_cacheHeight ||
            m_imageCache.size() > 64) {
            clearImageCache();
            m_cacheFramesCtx = framesCtxKey;
            m_cacheWidth = vaapiFrame->width;
            m_cacheHeight = vaapiFrame->height;
        }

        const uint32_t surfaceId =
            static_cast<uint32_t>(reinterpret_cast<uintptr_t>(vaapiFrame->data[3]));
        const bool canCache = (m_vaExportSurfaceHandle != nullptr &&
                               surfaceId != 0xFFFFFFFFu);

        EGLImageKHR bindImages[2] = {EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
        bool is10Bit = false;
        bool cacheHit = false;

        if (canCache) {
            auto it = m_imageCache.find(surfaceId);
            if (it != m_imageCache.end()) {
                bindImages[0] = it->second.images[0];
                bindImages[1] = it->second.images[1];
                is10Bit = it->second.is10Bit;
                cacheHit = true;
            }
        }

        if (!cacheHit) {
            // Preferred zero-wait path: export DMA-BUF fds directly via libva's
            // vaExportSurfaceHandle(DRM_PRIME_2) without calling vaSyncSurface().
            AVFrame* drmFrame = nullptr;
            std::vector<int> exportFds;
            uint32_t layerFmt[2] = {0, 0};
            int layerFd[2] = {-1, -1};
            uint32_t layerOffset[2] = {0, 0};
            uint32_t layerPitch[2] = {0, 0};
            uint64_t layerMod[2] = {DRM_FORMAT_MOD_INVALID, DRM_FORMAT_MOD_INVALID};
            bool haveDesc = false;

            if (canCache && vaapiFrame->hw_frames_ctx->data) {
                const auto* hfc =
                    reinterpret_cast<const AVHWFramesContext*>(vaapiFrame->hw_frames_ctx->data);
                if (hfc && hfc->device_ctx && hfc->device_ctx->hwctx) {
                    void* vaDisplay = *reinterpret_cast<void* const*>(hfc->device_ctx->hwctx);
                    if (vaDisplay) {
                        VaDrmPrimeDesc desc{};
                        const int expErr = m_vaExportSurfaceHandle(
                            vaDisplay, surfaceId, kVaMemTypeDrmPrime2,
                            kVaExportReadOnly | kVaExportSeparateLayers, &desc);
                        if (expErr == 0 && desc.num_layers >= 2 && desc.num_objects >= 1 &&
                            desc.layers[0].num_planes >= 1 && desc.layers[1].num_planes >= 1) {
                            bool ok = true;
                            for (int li = 0; li < 2; ++li) {
                                const uint32_t oi = desc.layers[li].object_index[0];
                                if (oi >= desc.num_objects || desc.objects[oi].fd < 0) {
                                    ok = false;
                                    break;
                                }
                                layerFmt[li] = desc.layers[li].drm_format;
                                layerFd[li] = desc.objects[oi].fd;
                                layerOffset[li] = desc.layers[li].offset[0];
                                layerPitch[li] = desc.layers[li].pitch[0];
                                layerMod[li] = desc.objects[oi].drm_format_modifier;
                            }
                            if (ok) {
                                exportFds.reserve(desc.num_objects);
                                for (uint32_t oi = 0; oi < desc.num_objects; ++oi) {
                                    exportFds.push_back(desc.objects[oi].fd);
                                }
                                haveDesc = true;
                            } else {
                                for (uint32_t oi = 0; oi < desc.num_objects; ++oi) {
                                    if (desc.objects[oi].fd >= 0) close(desc.objects[oi].fd);
                                }
                            }
                        } else if (expErr == 0) {
                            for (uint32_t oi = 0; oi < desc.num_objects; ++oi) {
                                if (desc.objects[oi].fd >= 0) close(desc.objects[oi].fd);
                            }
                        }
                    }
                }
            }

            if (!haveDesc) {
                drmFrame = av_frame_alloc();
                if (!drmFrame) return false;
                drmFrame->format = AV_PIX_FMT_DRM_PRIME;
                int mapErr = av_hwframe_map(drmFrame, vaapiFrame,
                                            AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT);
                if (mapErr < 0) {
                    av_frame_unref(drmFrame);
                    drmFrame->format = AV_PIX_FMT_DRM_PRIME;
                    mapErr = av_hwframe_map(drmFrame, vaapiFrame, AV_HWFRAME_MAP_READ);
                }
                if (mapErr < 0 || !drmFrame->data[0]) {
                    av_frame_free(&drmFrame);
                    if (!m_loggedMapFail) {
                        m_loggedMapFail = true;
                        std::cerr << "[VAAPI-EGL] av_hwframe_map(DRM_PRIME) failed: "
                                  << mapErr << std::endl;
                    }
                    return false;
                }
                const auto* desc =
                    reinterpret_cast<const AVDRMFrameDescriptor*>(drmFrame->data[0]);
                if (!desc || desc->nb_layers < 2 || desc->nb_objects < 1 ||
                    desc->layers[0].nb_planes < 1 || desc->layers[1].nb_planes < 1) {
                    av_frame_free(&drmFrame);
                    return false;
                }
                for (int li = 0; li < 2; ++li) {
                    const AVDRMLayerDescriptor& layer = desc->layers[li];
                    const AVDRMPlaneDescriptor& plane = layer.planes[0];
                    if (plane.object_index < 0 || plane.object_index >= desc->nb_objects) {
                        av_frame_free(&drmFrame);
                        return false;
                    }
                    const AVDRMObjectDescriptor& obj = desc->objects[plane.object_index];
                    layerFmt[li] = static_cast<uint32_t>(layer.format);
                    layerFd[li] = obj.fd;
                    layerOffset[li] = static_cast<uint32_t>(plane.offset);
                    layerPitch[li] = static_cast<uint32_t>(plane.pitch);
                    layerMod[li] = obj.format_modifier;
                }
            }

            const int widths[2] = {vaapiFrame->width, (vaapiFrame->width + 1) / 2};
            const int heights[2] = {vaapiFrame->height, (vaapiFrame->height + 1) / 2};
            for (int li = 0; li < 2; ++li) {
                if (layerFmt[li] == DRM_FORMAT_R16 || layerFmt[li] == DRM_FORMAT_GR1616) {
                    is10Bit = true;
                }
                auto tryCreate = [&](bool useMod) -> EGLImageKHR {
                    std::array<EGLAttrib, 24> attribs{};
                    size_t n = 0;
                    attribs[n++] = EGL_WIDTH;
                    attribs[n++] = static_cast<EGLAttrib>(widths[li]);
                    attribs[n++] = EGL_HEIGHT;
                    attribs[n++] = static_cast<EGLAttrib>(heights[li]);
                    attribs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
                    attribs[n++] = static_cast<EGLAttrib>(layerFmt[li]);
                    attribs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
                    attribs[n++] = static_cast<EGLAttrib>(layerFd[li]);
                    attribs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
                    attribs[n++] = static_cast<EGLAttrib>(layerOffset[li]);
                    attribs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
                    attribs[n++] = static_cast<EGLAttrib>(layerPitch[li]);
                    if (useMod && m_hasModifiers && layerMod[li] != DRM_FORMAT_MOD_INVALID) {
                        const uint64_t mod = layerMod[li];
                        attribs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
                        attribs[n++] = static_cast<EGLAttrib>(mod & 0xFFFFFFFFu);
                        attribs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
                        attribs[n++] = static_cast<EGLAttrib>((mod >> 32) & 0xFFFFFFFFu);
                    }
                    attribs[n++] = EGL_NONE;
                    EGLint intAttribs[24];
                    for (size_t k = 0; k < n; ++k) {
                        intAttribs[k] = static_cast<EGLint>(attribs[k]);
                    }
                    return m_eglCreateImageKHR(
                        m_eglDisplay, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                        nullptr, intAttribs);
                };
                bindImages[li] = tryCreate(true);
                if (bindImages[li] == EGL_NO_IMAGE_KHR &&
                    m_hasModifiers && layerMod[li] != DRM_FORMAT_MOD_INVALID) {
                    bindImages[li] = tryCreate(false);
                }
                if (bindImages[li] == EGL_NO_IMAGE_KHR) {
                    if (!m_loggedImportFail) {
                        m_loggedImportFail = true;
                        std::cerr << "[VAAPI-EGL] eglCreateImageKHR failed for layer "
                                  << li << " fmt=0x" << std::hex << layerFmt[li]
                                  << std::dec << " err=0x" << std::hex
                                  << m_eglGetError() << std::dec << std::endl;
                    }
                    break;
                }
            }

            // Close exported DMA-BUF fds immediately; EGLImage holds its own ref.
            for (int fd : exportFds) {
                if (fd >= 0) close(fd);
            }
            if (drmFrame) {
                av_frame_free(&drmFrame);
            }

            if (bindImages[0] == EGL_NO_IMAGE_KHR || bindImages[1] == EGL_NO_IMAGE_KHR) {
                for (int i = 0; i < 2; ++i) {
                    if (bindImages[i] != EGL_NO_IMAGE_KHR) {
                        m_eglDestroyImageKHR(m_eglDisplay, bindImages[i]);
                    }
                }
                return false;
            }

            if (canCache) {
                CachedSurfaceEntry entry{};
                entry.images[0] = bindImages[0];
                entry.images[1] = bindImages[1];
                entry.is10Bit = is10Bit;
                m_imageCache.emplace(surfaceId, entry);
            }
        }

        // Bind EGLImages into reusable GL textures.
        GLint prevActive = 0;
        m_glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
        m_glActiveTexture(GL_TEXTURE0);
        GLint prevTex0 = 0;
        m_glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex0);
        m_glBindTexture(GL_TEXTURE_2D, m_tex[0]);
        m_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, bindImages[0]);

        m_glActiveTexture(GL_TEXTURE1);
        GLint prevTex1 = 0;
        m_glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex1);
        m_glBindTexture(GL_TEXTURE_2D, m_tex[1]);
        m_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, bindImages[1]);

        m_glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex1));
        m_glActiveTexture(GL_TEXTURE0);
        m_glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex0));
        m_glActiveTexture(static_cast<GLenum>(prevActive));

        if (!canCache) {
            for (int i = 0; i < 2; ++i) {
                m_eglDestroyImageKHR(m_eglDisplay, bindImages[i]);
            }
        }

        // Keep an AVFrame ref to the currently displayed VASurface so libva
        // never reuses it while on screen.
        if (m_cachedVaFrame) {
            av_frame_free(&m_cachedVaFrame);
        }
        m_cachedVaFrame = av_frame_alloc();
        if (m_cachedVaFrame) {
            if (av_frame_ref(m_cachedVaFrame, vaapiFrame) < 0) {
                av_frame_free(&m_cachedVaFrame);
            }
        }
        m_cachedWidth = vaapiFrame->width;
        m_cachedHeight = vaapiFrame->height;
        m_cachedIs10Bit = is10Bit;
        m_cachedParams = params;
        m_cachedColorspace = vaapiFrame->colorspace;
        m_cachedColorRange = vaapiFrame->color_range;
        m_cachedValid = true;
        return true;
    }

    bool drawCached(SDL_Renderer* renderer, float x, float y, float w, float h,
                    int rendOutW, int rendOutH) {
        if (!m_ready || !m_cachedValid || !renderer || w <= 0.0f || h <= 0.0f ||
            rendOutW <= 0 || rendOutH <= 0) {
            return false;
        }
        if (SDL_GetRenderTarget(renderer) != nullptr) {
            return false;
        }

        // Ensure SDL3 finishes any queued clear/geometry before we draw via raw GL.
        SDL_FlushRenderer(renderer);

        // Save GL state touched by our pass.
        GLint prevProgram = 0;
        GLint prevActive = 0;
        GLint prevTex0 = 0;
        GLint prevTex1 = 0;
        GLint prevVbo = 0;
        GLint prevViewport[4] = {0, 0, 0, 0};
        m_glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
        m_glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
        m_glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevVbo);
        m_glGetIntegerv(GL_VIEWPORT, prevViewport);
        const GLboolean prevBlend = m_glIsEnabled(GL_BLEND);
        const GLboolean prevDepth = m_glIsEnabled(GL_DEPTH_TEST);
        const GLboolean prevScissor = m_glIsEnabled(GL_SCISSOR_TEST);
        const GLboolean prevCull = m_glIsEnabled(GL_CULL_FACE);

        m_glActiveTexture(GL_TEXTURE0);
        m_glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex0);
        m_glActiveTexture(GL_TEXTURE1);
        m_glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex1);

        // Configure draw state for full-quad video blit.
        m_glDisable(GL_BLEND);
        m_glDisable(GL_DEPTH_TEST);
        m_glDisable(GL_SCISSOR_TEST);
        m_glDisable(GL_CULL_FACE);

        const GLint vx = static_cast<GLint>(std::lround(x));
        const GLint vw = static_cast<GLint>(std::lround(w));
        const GLint vh = static_cast<GLint>(std::lround(h));
        const GLint vy = static_cast<GLint>(rendOutH) - static_cast<GLint>(std::lround(y)) - vh;
        m_glViewport(vx, vy, vw, vh);

        m_glUseProgram(m_program);

        m_glActiveTexture(GL_TEXTURE0);
        m_glBindTexture(GL_TEXTURE_2D, m_tex[0]);
        m_glUniform1i(m_uTexY, 0);

        m_glActiveTexture(GL_TEXTURE1);
        m_glBindTexture(GL_TEXTURE_2D, m_tex[1]);
        m_glUniform1i(m_uTexUV, 1);

        // Colorspace matrix selection: 0=BT.709, 1=BT.601, 2=BT.2020
        int csMode = 0;
        if (m_cachedColorspace == AVCOL_SPC_BT2020_NCL ||
            m_cachedColorspace == AVCOL_SPC_BT2020_CL ||
            m_cachedParams.hdrTransfer != HdrTransfer::None) {
            csMode = 2;
        } else if (m_cachedColorspace == AVCOL_SPC_BT470BG ||
                   m_cachedColorspace == AVCOL_SPC_SMPTE170M ||
                   m_cachedColorspace == AVCOL_SPC_SMPTE240M) {
            csMode = 1;
        } else if (m_cachedColorspace == AVCOL_SPC_UNSPECIFIED &&
                   m_cachedWidth < 1280 && m_cachedHeight < 720) {
            csMode = 1;
        }
        const int isFullRange = (m_cachedColorRange == AVCOL_RANGE_JPEG) ? 1 : 0;

        int hdrMode = 0;
        if (m_cachedParams.hdrTransfer == HdrTransfer::PQ) {
            hdrMode = 1;
        } else if (m_cachedParams.hdrTransfer == HdrTransfer::HLG) {
            hdrMode = 2;
        }

        // Compute white-balance RGB gains using ColorAdjust helper.
        float rGain = 1.0f, gGain = 1.0f, bGain = 1.0f;
        getGpuColorModulation(m_cachedParams.colorAdjust, rGain, gGain, bGain);
        const float brightness = m_cachedParams.colorAdjust.brightness / 255.0f;
        const float contrast = m_cachedParams.colorAdjust.contrast;
        const float saturation = m_cachedParams.colorAdjust.saturation;

        m_glUniform1i(m_uCsMode, csMode);
        m_glUniform1i(m_uFullRange, isFullRange);
        m_glUniform1i(m_uIs10Bit, m_cachedIs10Bit ? 1 : 0);
        m_glUniform1i(m_uHdrMode, hdrMode);
        m_glUniform1f(m_uSrcPeak, std::max(100.0f, m_cachedParams.srcPeakNits));
        m_glUniform1f(m_uDstPeak, std::max(50.0f, m_cachedParams.dstPeakNits));
        m_glUniform3f(m_uWbGain, rGain, gGain, bGain);
        m_glUniform3f(m_uBcs, brightness, contrast, saturation);

        m_glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
        m_glEnableVertexAttribArray(static_cast<GLuint>(m_aPos));
        m_glEnableVertexAttribArray(static_cast<GLuint>(m_aUv));
        m_glVertexAttribPointer(static_cast<GLuint>(m_aPos), 2, GL_FLOAT, GL_FALSE,
                                4 * sizeof(float), nullptr);
        m_glVertexAttribPointer(static_cast<GLuint>(m_aUv), 2, GL_FLOAT, GL_FALSE,
                                4 * sizeof(float),
                                reinterpret_cast<const void*>(2 * sizeof(float)));

        m_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        m_glDisableVertexAttribArray(static_cast<GLuint>(m_aPos));
        m_glDisableVertexAttribArray(static_cast<GLuint>(m_aUv));

        // Restore SDL3 GL state.
        m_glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevVbo));
        m_glActiveTexture(GL_TEXTURE1);
        m_glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex1));
        m_glActiveTexture(GL_TEXTURE0);
        m_glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex0));
        m_glActiveTexture(static_cast<GLenum>(prevActive));
        m_glUseProgram(static_cast<GLuint>(prevProgram));
        m_glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
        if (prevBlend) m_glEnable(GL_BLEND); else m_glDisable(GL_BLEND);
        if (prevDepth) m_glEnable(GL_DEPTH_TEST); else m_glDisable(GL_DEPTH_TEST);
        if (prevScissor) m_glEnable(GL_SCISSOR_TEST); else m_glDisable(GL_SCISSOR_TEST);
        if (prevCull) m_glEnable(GL_CULL_FACE); else m_glDisable(GL_CULL_FACE);
        return true;
    }

private:
    // Stable libva VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 ABI (va/va_drmcommon.h).
    static constexpr uint32_t kVaMemTypeDrmPrime2 = 0x40000000u;
    static constexpr uint32_t kVaExportReadOnly = 0x0001u;
    static constexpr uint32_t kVaExportSeparateLayers = 0x0004u;

    struct VaDrmPrimeDesc {
        uint32_t fourcc;
        uint32_t width;
        uint32_t height;
        uint32_t num_objects;
        struct {
            int fd;
            uint32_t size;
            uint64_t drm_format_modifier;
        } objects[4];
        uint32_t num_layers;
        struct {
            uint32_t drm_format;
            uint32_t num_planes;
            uint32_t object_index[4];
            uint32_t offset[4];
            uint32_t pitch[4];
        } layers[4];
    };

    using VaExportSurfaceHandleFn = int (*)(void*, uint32_t, uint32_t, uint32_t, void*);

    void initLibVaExport() {
        if (m_vaExportSurfaceHandle) {
            return;
        }
        void* libva = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
        if (!libva) {
            return;
        }
        void* sym = dlsym(libva, "vaExportSurfaceHandle");
        if (sym) {
            assignProc(m_vaExportSurfaceHandle, sym);
        }
    }

    template <typename T>
    static void assignProc(T& dst, void* ptr) {
        std::memcpy(&dst, &ptr, sizeof(dst));
    }

    template <typename T>
    static bool loadGlProc(T& dst, const char* name) {
        SDL_FunctionPointer fp = SDL_GL_GetProcAddress(name);
        if (!fp) {
            return false;
        }
        void* raw = nullptr;
        std::memcpy(&raw, &fp, sizeof(raw));
        assignProc(dst, raw);
        return true;
    }

    template <typename T>
    static bool loadEglProc(T& dst, const char* name) {
        SDL_FunctionPointer fp = SDL_EGL_GetProcAddress(name);
        if (!fp) {
            return false;
        }
        void* raw = nullptr;
        std::memcpy(&raw, &fp, sizeof(raw));
        assignProc(dst, raw);
        return true;
    }

    bool loadProcs() {
        return loadEglProc(m_eglCreateImageKHR, "eglCreateImageKHR") &&
               loadEglProc(m_eglDestroyImageKHR, "eglDestroyImageKHR") &&
               loadGlProc(m_glEGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES") &&
               loadGlProc(m_glGenTextures, "glGenTextures") &&
               loadGlProc(m_glDeleteTextures, "glDeleteTextures") &&
               loadGlProc(m_glBindTexture, "glBindTexture") &&
               loadGlProc(m_glTexParameteri, "glTexParameteri") &&
               loadGlProc(m_glActiveTexture, "glActiveTexture") &&
               loadGlProc(m_glGenBuffers, "glGenBuffers") &&
               loadGlProc(m_glDeleteBuffers, "glDeleteBuffers") &&
               loadGlProc(m_glBindBuffer, "glBindBuffer") &&
               loadGlProc(m_glBufferData, "glBufferData") &&
               loadGlProc(m_glCreateShader, "glCreateShader") &&
               loadGlProc(m_glShaderSource, "glShaderSource") &&
               loadGlProc(m_glCompileShader, "glCompileShader") &&
               loadGlProc(m_glGetShaderiv, "glGetShaderiv") &&
               loadGlProc(m_glGetShaderInfoLog, "glGetShaderInfoLog") &&
               loadGlProc(m_glDeleteShader, "glDeleteShader") &&
               loadGlProc(m_glCreateProgram, "glCreateProgram") &&
               loadGlProc(m_glAttachShader, "glAttachShader") &&
               loadGlProc(m_glLinkProgram, "glLinkProgram") &&
               loadGlProc(m_glGetProgramiv, "glGetProgramiv") &&
               loadGlProc(m_glGetProgramInfoLog, "glGetProgramInfoLog") &&
               loadGlProc(m_glDeleteProgram, "glDeleteProgram") &&
               loadGlProc(m_glUseProgram, "glUseProgram") &&
               loadGlProc(m_glGetUniformLocation, "glGetUniformLocation") &&
               loadGlProc(m_glGetAttribLocation, "glGetAttribLocation") &&
               loadGlProc(m_glUniform1i, "glUniform1i") &&
               loadGlProc(m_glUniform1f, "glUniform1f") &&
               loadGlProc(m_glUniform3f, "glUniform3f") &&
               loadGlProc(m_glEnableVertexAttribArray, "glEnableVertexAttribArray") &&
               loadGlProc(m_glDisableVertexAttribArray, "glDisableVertexAttribArray") &&
               loadGlProc(m_glVertexAttribPointer, "glVertexAttribPointer") &&
               loadGlProc(m_glDrawArrays, "glDrawArrays") &&
               loadGlProc(m_glGetIntegerv, "glGetIntegerv") &&
               loadGlProc(m_glIsEnabled, "glIsEnabled") &&
               loadGlProc(m_glEnable, "glEnable") &&
               loadGlProc(m_glDisable, "glDisable") &&
               loadGlProc(m_glViewport, "glViewport");
    }

    GLuint compileShader(GLenum type, const char* src) {
        GLuint sh = m_glCreateShader(type);
        if (!sh) return 0;
        m_glShaderSource(sh, 1, &src, nullptr);
        m_glCompileShader(sh);
        GLint ok = 0;
        m_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024] = {};
            m_glGetShaderInfoLog(sh, sizeof(log) - 1, nullptr, log);
            std::cerr << "[VAAPI-EGL] Shader compile error: " << log << std::endl;
            m_glDeleteShader(sh);
            return 0;
        }
        return sh;
    }

    bool createGlResources() {
        const char* vsSrc = m_isGles
            ? R"(attribute vec2 aPos;
attribute vec2 aUv;
varying vec2 vUv;
void main() {
    vUv = aUv;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)"
            : R"(#version 120
attribute vec2 aPos;
attribute vec2 aUv;
varying vec2 vUv;
void main() {
    vUv = aUv;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)";

        const char* fsSrc = m_isGles
            ? R"(precision highp float;
varying vec2 vUv;
uniform sampler2D uTexY;
uniform sampler2D uTexUV;
uniform int uCsMode;
uniform int uFullRange;
uniform int uIs10Bit;
uniform int uHdrMode;
uniform float uSrcPeak;
uniform float uDstPeak;
uniform vec3 uWbGain;
uniform vec3 uBcs;

vec3 pqToLinear(vec3 v) {
    v = clamp(v, 0.0, 1.0);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 p = pow(v, vec3(1.0 / m2));
    vec3 num = max(p - c1, vec3(0.0));
    vec3 den = c2 - c3 * p;
    return pow(num / max(den, vec3(1e-6)), vec3(1.0 / m1)) * 10000.0;
}

vec3 linearToPq(vec3 nits) {
    vec3 y = clamp(nits / 10000.0, 0.0, 1.0);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 ym = pow(y, vec3(m1));
    return pow((c1 + c2 * ym) / (1.0 + c3 * ym), vec3(m2));
}

float hlgInvOetf(float c) {
    return (c <= 0.5)
        ? (c * c / 3.0)
        : ((exp((c - 0.55991073) / 0.17883277) + 0.28466892) / 12.0);
}

vec3 hlgToLinear(vec3 e) {
    e = clamp(e, 0.0, 1.0);
    vec3 scene = vec3(hlgInvOetf(e.r), hlgInvOetf(e.g), hlgInvOetf(e.b));
    float ys = dot(scene, vec3(0.2627, 0.6780, 0.0593));
    return scene * 1000.0 * pow(max(ys, 1e-6), 0.2);
}

float bt2390Eetf(float e, float srcPeak, float dstPeak) {
    if (e <= 0.0) {
        return 0.0;
    }
    float pqSrcPeak = linearToPq(vec3(max(srcPeak, 1.0))).x;
    if (pqSrcPeak <= 1e-5) {
        return 0.0;
    }
    float e1 = clamp(linearToPq(vec3(min(e, srcPeak))).x / pqSrcPeak, 0.0, 1.0);
    float maxLum = linearToPq(vec3(max(dstPeak, 1.0))).x / pqSrcPeak;
    if (maxLum >= 1.0) {
        return min(e, dstPeak);
    }
    float ks = clamp(1.5 * maxLum - 0.5, 0.0, 0.9999);
    float e2 = e1;
    if (e1 > ks) {
        float t = clamp((e1 - ks) / max(1.0 - ks, 1e-5), 0.0, 1.0);
        float t2 = t * t;
        float t3 = t2 * t;
        e2 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks
           + (t3 - 2.0 * t2 + t) * (1.0 - ks)
           + (-2.0 * t3 + 3.0 * t2) * maxLum;
    }
    return pqToLinear(vec3(e2 * pqSrcPeak)).x;
}

vec3 linearToBt709(vec3 l) {
    l = clamp(l, 0.0, 1.0);
    vec3 hi = 1.099 * pow(l, vec3(0.45)) - 0.099;
    vec3 lo = 4.5 * l;
    return mix(lo, hi, step(vec3(0.018), l));
}

void main() {
    float y = texture2D(uTexY, vUv).r;
    vec2 uv = texture2D(uTexUV, vUv).rg;
    if (uFullRange == 0) {
        if (uIs10Bit != 0) {
            // P010LE in R16/GR1616 stores 10-bit code values in upper bits (<< 6).
            y = (y - 4096.0 / 65535.0) * (65535.0 / 56064.0);
            uv = (uv - 32768.0 / 65535.0) * (65535.0 / 57344.0);
        } else {
            y = (y - 16.0 / 255.0) * (255.0 / 219.0);
            uv = (uv - 128.0 / 255.0) * (255.0 / 224.0);
        }
    } else {
        uv = (uIs10Bit != 0) ? (uv - 32768.0 / 65535.0) : (uv - 0.5);
    }
    vec3 rgb;
    if (uCsMode == 2) {
        rgb = vec3(
            y + 1.4746 * uv.y,
            y - 0.16455 * uv.x - 0.57135 * uv.y,
            y + 1.8814 * uv.x);
    } else if (uCsMode == 1) {
        rgb = vec3(
            y + 1.402 * uv.y,
            y - 0.344136 * uv.x - 0.714136 * uv.y,
            y + 1.772 * uv.x);
    } else {
        rgb = vec3(
            y + 1.5748 * uv.y,
            y - 0.187324 * uv.x - 0.468124 * uv.y,
            y + 1.8556 * uv.x);
    }
    rgb = clamp(rgb, 0.0, 1.0);

    if (uHdrMode != 0) {
        vec3 nits = (uHdrMode == 1) ? pqToLinear(rgb) : hlgToLinear(rgb);
        float maxC = max(nits.r, max(nits.g, nits.b));
        if (maxC > 1e-5) {
            float mapped = bt2390Eetf(maxC, uSrcPeak, uDstPeak);
            nits *= mapped / maxC;
        }
        vec3 lin = max(nits / uDstPeak, vec3(0.0));
        // Identity-plus-difference BT.2020 -> BT.709 matrix preserves neutral greys.
        lin = vec3(
            lin.r + 0.6605 * (lin.r - lin.g) - 0.0728 * (lin.b - lin.g),
            lin.g - 0.1246 * (lin.r - lin.g) - 0.0083 * (lin.b - lin.g),
            lin.b - 0.0182 * (lin.r - lin.g) - 0.1187 * (lin.g - lin.b));
        rgb = linearToBt709(lin);
    }

    rgb = (rgb - 0.5) * uBcs.y + 0.5 + uBcs.x;
    float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    rgb = mix(vec3(luma), rgb, uBcs.z);
    rgb = clamp(rgb * uWbGain, 0.0, 1.0);
    gl_FragColor = vec4(rgb, 1.0);
}
)"
            : R"(#version 120
varying vec2 vUv;
uniform sampler2D uTexY;
uniform sampler2D uTexUV;
uniform int uCsMode;
uniform int uFullRange;
uniform int uIs10Bit;
uniform int uHdrMode;
uniform float uSrcPeak;
uniform float uDstPeak;
uniform vec3 uWbGain;
uniform vec3 uBcs;

vec3 pqToLinear(vec3 v) {
    v = clamp(v, 0.0, 1.0);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 p = pow(v, vec3(1.0 / m2));
    vec3 num = max(p - c1, vec3(0.0));
    vec3 den = c2 - c3 * p;
    return pow(num / max(den, vec3(1e-6)), vec3(1.0 / m1)) * 10000.0;
}

vec3 linearToPq(vec3 nits) {
    vec3 y = clamp(nits / 10000.0, 0.0, 1.0);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 ym = pow(y, vec3(m1));
    return pow((c1 + c2 * ym) / (1.0 + c3 * ym), vec3(m2));
}

float hlgInvOetf(float c) {
    return (c <= 0.5)
        ? (c * c / 3.0)
        : ((exp((c - 0.55991073) / 0.17883277) + 0.28466892) / 12.0);
}

vec3 hlgToLinear(vec3 e) {
    e = clamp(e, 0.0, 1.0);
    vec3 scene = vec3(hlgInvOetf(e.r), hlgInvOetf(e.g), hlgInvOetf(e.b));
    float ys = dot(scene, vec3(0.2627, 0.6780, 0.0593));
    return scene * 1000.0 * pow(max(ys, 1e-6), 0.2);
}

float bt2390Eetf(float e, float srcPeak, float dstPeak) {
    if (e <= 0.0) {
        return 0.0;
    }
    float pqSrcPeak = linearToPq(vec3(max(srcPeak, 1.0))).x;
    if (pqSrcPeak <= 1e-5) {
        return 0.0;
    }
    float e1 = clamp(linearToPq(vec3(min(e, srcPeak))).x / pqSrcPeak, 0.0, 1.0);
    float maxLum = linearToPq(vec3(max(dstPeak, 1.0))).x / pqSrcPeak;
    if (maxLum >= 1.0) {
        return min(e, dstPeak);
    }
    float ks = clamp(1.5 * maxLum - 0.5, 0.0, 0.9999);
    float e2 = e1;
    if (e1 > ks) {
        float t = clamp((e1 - ks) / max(1.0 - ks, 1e-5), 0.0, 1.0);
        float t2 = t * t;
        float t3 = t2 * t;
        e2 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks
           + (t3 - 2.0 * t2 + t) * (1.0 - ks)
           + (-2.0 * t3 + 3.0 * t2) * maxLum;
    }
    return pqToLinear(vec3(e2 * pqSrcPeak)).x;
}

vec3 linearToBt709(vec3 l) {
    l = clamp(l, 0.0, 1.0);
    vec3 hi = 1.099 * pow(l, vec3(0.45)) - 0.099;
    vec3 lo = 4.5 * l;
    return mix(lo, hi, step(vec3(0.018), l));
}

void main() {
    float y = texture2D(uTexY, vUv).r;
    vec2 uv = texture2D(uTexUV, vUv).rg;
    if (uFullRange == 0) {
        if (uIs10Bit != 0) {
            // P010LE in R16/GR1616 stores 10-bit code values in upper bits (<< 6).
            y = (y - 4096.0 / 65535.0) * (65535.0 / 56064.0);
            uv = (uv - 32768.0 / 65535.0) * (65535.0 / 57344.0);
        } else {
            y = (y - 16.0 / 255.0) * (255.0 / 219.0);
            uv = (uv - 128.0 / 255.0) * (255.0 / 224.0);
        }
    } else {
        uv = (uIs10Bit != 0) ? (uv - 32768.0 / 65535.0) : (uv - 0.5);
    }
    vec3 rgb;
    if (uCsMode == 2) {
        rgb = vec3(
            y + 1.4746 * uv.y,
            y - 0.16455 * uv.x - 0.57135 * uv.y,
            y + 1.8814 * uv.x);
    } else if (uCsMode == 1) {
        rgb = vec3(
            y + 1.402 * uv.y,
            y - 0.344136 * uv.x - 0.714136 * uv.y,
            y + 1.772 * uv.x);
    } else {
        rgb = vec3(
            y + 1.5748 * uv.y,
            y - 0.187324 * uv.x - 0.468124 * uv.y,
            y + 1.8556 * uv.x);
    }
    rgb = clamp(rgb, 0.0, 1.0);

    if (uHdrMode != 0) {
        vec3 nits = (uHdrMode == 1) ? pqToLinear(rgb) : hlgToLinear(rgb);
        float maxC = max(nits.r, max(nits.g, nits.b));
        if (maxC > 1e-5) {
            float mapped = bt2390Eetf(maxC, uSrcPeak, uDstPeak);
            nits *= mapped / maxC;
        }
        vec3 lin = max(nits / uDstPeak, vec3(0.0));
        lin = vec3(
            lin.r + 0.6605 * (lin.r - lin.g) - 0.0728 * (lin.b - lin.g),
            lin.g - 0.1246 * (lin.r - lin.g) - 0.0083 * (lin.b - lin.g),
            lin.b - 0.0182 * (lin.r - lin.g) - 0.1187 * (lin.g - lin.b));
        rgb = linearToBt709(lin);
    }

    rgb = (rgb - 0.5) * uBcs.y + 0.5 + uBcs.x;
    float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    rgb = mix(vec3(luma), rgb, uBcs.z);
    rgb = clamp(rgb * uWbGain, 0.0, 1.0);
    gl_FragColor = vec4(rgb, 1.0);
}
)";

        GLuint vs = compileShader(GL_VERTEX_SHADER, vsSrc);
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsSrc);
        if (!vs || !fs) {
            if (vs) m_glDeleteShader(vs);
            if (fs) m_glDeleteShader(fs);
            return false;
        }
        m_program = m_glCreateProgram();
        m_glAttachShader(m_program, vs);
        m_glAttachShader(m_program, fs);
        m_glLinkProgram(m_program);
        m_glDeleteShader(vs);
        m_glDeleteShader(fs);

        GLint linked = 0;
        m_glGetProgramiv(m_program, GL_LINK_STATUS, &linked);
        if (!linked) {
            char log[1024] = {};
            m_glGetProgramInfoLog(m_program, sizeof(log) - 1, nullptr, log);
            std::cerr << "[VAAPI-EGL] Program link error: " << log << std::endl;
            m_glDeleteProgram(m_program);
            m_program = 0;
            return false;
        }

        m_aPos = m_glGetAttribLocation(m_program, "aPos");
        m_aUv = m_glGetAttribLocation(m_program, "aUv");
        m_uTexY = m_glGetUniformLocation(m_program, "uTexY");
        m_uTexUV = m_glGetUniformLocation(m_program, "uTexUV");
        m_uCsMode = m_glGetUniformLocation(m_program, "uCsMode");
        m_uFullRange = m_glGetUniformLocation(m_program, "uFullRange");
        m_uIs10Bit = m_glGetUniformLocation(m_program, "uIs10Bit");
        m_uHdrMode = m_glGetUniformLocation(m_program, "uHdrMode");
        m_uSrcPeak = m_glGetUniformLocation(m_program, "uSrcPeak");
        m_uDstPeak = m_glGetUniformLocation(m_program, "uDstPeak");
        m_uWbGain = m_glGetUniformLocation(m_program, "uWbGain");
        m_uBcs = m_glGetUniformLocation(m_program, "uBcs");

        static const float kQuad[16] = {
            -1.0f, -1.0f, 0.0f, 1.0f,
             1.0f, -1.0f, 1.0f, 1.0f,
            -1.0f,  1.0f, 0.0f, 0.0f,
             1.0f,  1.0f, 1.0f, 0.0f,
        };
        GLint prevVbo = 0;
        m_glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevVbo);
        m_glGenBuffers(1, &m_vbo);
        m_glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
        m_glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
        m_glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevVbo));

        GLint prevTex = 0;
        m_glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        m_glGenTextures(2, m_tex);
        for (int i = 0; i < 2; ++i) {
            m_glBindTexture(GL_TEXTURE_2D, m_tex[i]);
            m_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            m_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            m_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            m_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        m_glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        return (m_aPos >= 0 && m_aUv >= 0);
    }

    EGLDisplay m_eglDisplay = EGL_NO_DISPLAY;
    bool m_ready = false;
    bool m_isGles = false;
    bool m_hasModifiers = false;
    bool m_loggedMapFail = false;
    bool m_loggedImportFail = false;

    GLuint m_tex[2] = {0, 0};
    GLuint m_vbo = 0;
    GLuint m_program = 0;

    GLint m_aPos = -1;
    GLint m_aUv = -1;
    GLint m_uTexY = -1;
    GLint m_uTexUV = -1;
    GLint m_uCsMode = -1;
    GLint m_uFullRange = -1;
    GLint m_uIs10Bit = -1;
    GLint m_uHdrMode = -1;
    GLint m_uSrcPeak = -1;
    GLint m_uDstPeak = -1;
    GLint m_uWbGain = -1;
    GLint m_uBcs = -1;

    struct CachedSurfaceEntry {
        EGLImageKHR images[2] = {EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
        bool is10Bit = false;
    };
    std::unordered_map<uint32_t, CachedSurfaceEntry> m_imageCache;
    const void* m_cacheFramesCtx = nullptr;
    int m_cacheWidth = 0;
    int m_cacheHeight = 0;
    AVFrame* m_cachedVaFrame = nullptr;
    bool m_cachedValid = false;
    int m_cachedWidth = 0;
    int m_cachedHeight = 0;
    bool m_cachedIs10Bit = false;
    VaapiRenderParams m_cachedParams{};
    AVColorSpace m_cachedColorspace = AVCOL_SPC_UNSPECIFIED;
    AVColorRange m_cachedColorRange = AVCOL_RANGE_UNSPECIFIED;

    VaExportSurfaceHandleFn m_vaExportSurfaceHandle = nullptr;
    const char* (*m_eglQueryString)(EGLDisplay, EGLint) = nullptr;
    EGLint (*m_eglGetError)(void) = nullptr;
    PFNEGLCREATEIMAGEKHRPROC m_eglCreateImageKHR = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC m_eglDestroyImageKHR = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC m_glEGLImageTargetTexture2DOES = nullptr;
    void (*m_glGenTextures)(GLsizei, GLuint*) = nullptr;
    void (*m_glDeleteTextures)(GLsizei, const GLuint*) = nullptr;
    void (*m_glBindTexture)(GLenum, GLuint) = nullptr;
    void (*m_glTexParameteri)(GLenum, GLenum, GLint) = nullptr;
    void (*m_glActiveTexture)(GLenum) = nullptr;
    void (*m_glGenBuffers)(GLsizei, GLuint*) = nullptr;
    void (*m_glDeleteBuffers)(GLsizei, const GLuint*) = nullptr;
    void (*m_glBindBuffer)(GLenum, GLuint) = nullptr;
    void (*m_glBufferData)(GLenum, GLsizeiptr, const void*, GLenum) = nullptr;
    GLuint (*m_glCreateShader)(GLenum) = nullptr;
    void (*m_glShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*) = nullptr;
    void (*m_glCompileShader)(GLuint) = nullptr;
    void (*m_glGetShaderiv)(GLuint, GLenum, GLint*) = nullptr;
    void (*m_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*) = nullptr;
    void (*m_glDeleteShader)(GLuint) = nullptr;
    GLuint (*m_glCreateProgram)(void) = nullptr;
    void (*m_glAttachShader)(GLuint, GLuint) = nullptr;
    void (*m_glLinkProgram)(GLuint) = nullptr;
    void (*m_glGetProgramiv)(GLuint, GLenum, GLint*) = nullptr;
    void (*m_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*) = nullptr;
    void (*m_glDeleteProgram)(GLuint) = nullptr;
    void (*m_glUseProgram)(GLuint) = nullptr;
    GLint (*m_glGetUniformLocation)(GLuint, const GLchar*) = nullptr;
    GLint (*m_glGetAttribLocation)(GLuint, const GLchar*) = nullptr;
    void (*m_glUniform1i)(GLint, GLint) = nullptr;
    void (*m_glUniform1f)(GLint, GLfloat) = nullptr;
    void (*m_glUniform3f)(GLint, GLfloat, GLfloat, GLfloat) = nullptr;
    void (*m_glEnableVertexAttribArray)(GLuint) = nullptr;
    void (*m_glDisableVertexAttribArray)(GLuint) = nullptr;
    void (*m_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) = nullptr;
    void (*m_glDrawArrays)(GLenum, GLint, GLsizei) = nullptr;
    void (*m_glGetIntegerv)(GLenum, GLint*) = nullptr;
    GLboolean (*m_glIsEnabled)(GLenum) = nullptr;
    void (*m_glEnable)(GLenum) = nullptr;
    void (*m_glDisable)(GLenum) = nullptr;
    void (*m_glViewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
};

} // namespace naikav::video

#else // EGL/GL/DRM dev headers absent (e.g. minimal ARM64/Raspberry Pi OS)

namespace naikav::video {

struct VaapiRenderParams {
    HdrTransfer hdrTransfer = HdrTransfer::None;
    float srcPeakNits = 1000.0f;
    float dstPeakNits = 100.0f;
    // cppcheck-suppress unusedStructMember
    ColorAdjustSettings colorAdjust{};
};

class VaapiEglProcessor {
public:
    VaapiEglProcessor() = default;
    ~VaapiEglProcessor() = default;

    VaapiEglProcessor(const VaapiEglProcessor&) = delete;
    VaapiEglProcessor& operator=(const VaapiEglProcessor&) = delete;

    static bool isReady() { return false; }
    static bool hasCachedFrame() { return false; }
    static int cachedWidth() { return 0; }
    static int cachedHeight() { return 0; }
    static bool cachedIs10Bit() { return false; }

    static bool init(SDL_Renderer*) { return false; }
    static void clearImageCache() {}
    static void clearCachedFrame() {}
    static void shutdown() {}
    static bool setFrame(const AVFrame*, const VaapiRenderParams&) { return false; }
    static bool drawCached(SDL_Renderer*, float, float, float, float, int, int) { return false; }
};

} // namespace naikav::video

#endif // __has_include(EGL/GL/DRM)

#endif // __linux__

