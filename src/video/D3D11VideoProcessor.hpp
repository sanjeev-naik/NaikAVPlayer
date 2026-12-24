#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d11.h>
#include <dxgi.h>
#include <SDL3/SDL.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <immintrin.h>
#include <intrin.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "video/ColorAdjust.hpp"
#include "video/ToneMapper.hpp"

namespace naikav {
namespace video {

// Recursive lock shared between FFmpeg D3D11VA decoding threads and the
// render-thread D3D11VideoProcessor so immediate device-context operations
// never race across threads.
struct D3D11SharedDeviceLock {
    std::recursive_mutex mtx;

    static void lockCallback(void* ctx) {
        if (ctx) {
            static_cast<D3D11SharedDeviceLock*>(ctx)->mtx.lock();
        }
    }

    static void unlockCallback(void* ctx) {
        if (ctx) {
            static_cast<D3D11SharedDeviceLock*>(ctx)->mtx.unlock();
        }
    }
};

struct D3D11RenderParams {
    HdrTransfer hdrTransfer = HdrTransfer::None;
    float srcPeakNits = kDefaultSourcePeakNits;
    float dstPeakNits = 100.0f;
    ColorAdjustSettings colorAdjust{};
    int targetWidth = 0;
    int targetHeight = 0;
};

class D3D11VideoProcessor {
public:
    D3D11VideoProcessor() = default;
    ~D3D11VideoProcessor() { shutdown(); }

    D3D11VideoProcessor(const D3D11VideoProcessor&) = delete;
    D3D11VideoProcessor& operator=(const D3D11VideoProcessor&) = delete;

    bool init(SDL_Renderer* renderer) {
        shutdown();
        if (!renderer) {
            return false;
        }
        SDL_PropertiesID props = SDL_GetRendererProperties(renderer);
        if (!props) {
            return false;
        }
        auto* dev = static_cast<ID3D11Device*>(
            SDL_GetPointerProperty(props, SDL_PROP_RENDERER_D3D11_DEVICE_POINTER, nullptr));
        if (!dev) {
            return false;
        }

        // Verify D3D11 compiler is available dynamically before claiming GPU shader support.
        if (!loadD3DCompile()) {
            return false;
        }

        m_renderer = renderer;
        m_device = dev;
        m_device->AddRef();
        m_device->GetImmediateContext(&m_context);
        if (!m_context) {
            shutdown();
            return false;
        }

        // Protect immediate context across SDL/render thread and FFmpeg D3D11VA thread.
        static const GUID kIidId3d10Multithread = {
            0x9b7e4e00, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
        ID3D10Multithread* mt = nullptr;
        if (SUCCEEDED(m_device->QueryInterface(kIidId3d10Multithread, reinterpret_cast<void**>(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        } else if (SUCCEEDED(m_context->QueryInterface(kIidId3d10Multithread, reinterpret_cast<void**>(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }

        m_sharedLock = std::make_shared<D3D11SharedDeviceLock>();
        if (!createPipelineResources()) {
            shutdown();
            return false;
        }

        m_ready = true;
        return true;
    }

    void abandonOnDeviceLost() {
        // After SDL_EVENT_RENDER_DEVICE_LOST, SDL3's D3D11 backend may have
        // already destroyed its device and unloaded d3d11.dll. Never invoke
        // COM ->Release() on unmapped vtables in that state.
        m_hwCopyTex = nullptr;
        m_hwCopySrvY = nullptr;
        m_hwCopySrvUv = nullptr;
        m_hwCopyW = 0;
        m_hwCopyH = 0;
        m_hwCopyFmt = DXGI_FORMAT_UNKNOWN;
        for (int b = 0; b < 2; ++b) {
            m_dynBuf[b] = nullptr;
            m_dynBufSrv[b] = nullptr;
        }
        m_dynBufSizeBytes = 0;
        m_dynBufIndex = 0;
        m_shaderOutSdlTex = nullptr;
        m_shaderOutTex = nullptr;
        m_shaderOutRtv = nullptr;
        m_shaderOutW = 0;
        m_shaderOutH = 0;
        m_directNv12SdlTex = nullptr;
        m_directNv12Tex = nullptr;
        m_directNv12W = 0;
        m_directNv12H = 0;
        m_vpOutSdlTex = nullptr;
        m_vpOutView = nullptr;
        m_vpOutTex = nullptr;
        m_videoProcessor = nullptr;
        m_videoEnum = nullptr;
        m_videoContext = nullptr;
        m_videoDevice = nullptr;
        m_vpSrcW = 0;
        m_vpSrcH = 0;
        m_vpDstW = 0;
        m_vpDstH = 0;
        m_vpFailed = false;
        m_hdrLutSrv = nullptr;
        m_hdrLutTex = nullptr;
        m_rasterState = nullptr;
        m_opaqueBlend = nullptr;
        m_linearSampler = nullptr;
        m_constBuffer = nullptr;
        m_ps = nullptr;
        m_vs = nullptr;
        m_context = nullptr;
        m_device = nullptr;
        m_d3dCompile = nullptr;
        m_compilerDll = nullptr;
        m_renderer = nullptr;
        m_ready = false;
        m_hasCachedShaderFrame = false;
    }

    void shutdown() {
        if (m_uploadWorkerStarted) {
            if (m_profCount > 0) {
                const double inv = 1.0 / (1000.0 * static_cast<double>(m_profCount));
                std::cout << "[D3D11UploadProf] frames=" << m_profCount
                          << " map_ms=" << (m_profMapUs * inv)
                          << " copy_ms=" << (m_profCopyUs * inv)
                          << " wait_ms=" << (m_profWaitUs * inv)
                          << " unmap_ms=" << (m_profUnmapUs * inv)
                          << " worker_ms=" << (m_profWorkerUs.load(std::memory_order_relaxed) * inv)
                          << std::endl;
            }
        }
        stopUploadWorker();
        if (!GetModuleHandleA("d3d11.dll")) {
            abandonOnDeviceLost();
            return;
        }
        releaseInputTextures();
        releaseOutputTextures();
        releasePipelineResources();
        if (m_context) {
            m_context->Release();
            m_context = nullptr;
        }
        if (m_device) {
            m_device->Release();
            m_device = nullptr;
        }
        if (m_compilerDll) {
            FreeLibrary(m_compilerDll);
            m_compilerDll = nullptr;
        }
        m_d3dCompile = nullptr;
        m_renderer = nullptr;
        m_ready = false;
        m_hasCachedShaderFrame = false;
    }

    bool isReady() const { return m_ready; }
    struct UploadProfileStats {
        uint64_t frames = 0;
        double mapMs = 0.0;
        double copyMs = 0.0;
        double waitMs = 0.0;
        double unmapMs = 0.0;
        double workerMs = 0.0;
    };
    UploadProfileStats getUploadProfile() const {
        UploadProfileStats s;
        s.frames = m_profCount;
        if (m_profCount > 0) {
            const double inv = 1.0 / (1000.0 * static_cast<double>(m_profCount));
            s.mapMs = m_profMapUs * inv;
            s.copyMs = m_profCopyUs * inv;
            s.waitMs = m_profWaitUs * inv;
            s.unmapMs = m_profUnmapUs * inv;
            s.workerMs = m_profWorkerUs.load(std::memory_order_relaxed) * inv;
        }
        return s;
    }
    bool hasCachedShaderFrame() const { return m_hasCachedShaderFrame; }
    void clearCachedShaderFrame() { m_hasCachedShaderFrame = false; }
    ID3D11Device* device() const { return m_device; }
    std::shared_ptr<D3D11SharedDeviceLock> sharedLock() const { return m_sharedLock; }

    // Uploads AVFrame to GPU staging/copy surface ONLY (no fullscreen offscreen RT draw).
    // Returns true on success. If fast zero-shader direct NV12 path applies, outDirectTex
    // is non-null; otherwise cached shader inputs are ready for drawCachedToCurrentTarget().
    bool uploadFrameForShader(const AVFrame* frame,
                              const D3D11RenderParams& params,
                              SDL_Texture*& outDirectTex,
                              int& outWidth,
                              int& outHeight) {
        outDirectTex = nullptr;
        outWidth = 0;
        outHeight = 0;
        if (!m_ready || !frame || frame->width <= 0 || frame->height <= 0) {
            return false;
        }

        const int srcW = frame->width;
        const int srcH = frame->height;
        const int targetW = (params.targetWidth > 0) ? params.targetWidth : srcW;
        const int targetH = (params.targetHeight > 0) ? params.targetHeight : srcH;

        std::lock_guard<std::recursive_mutex> lk(m_sharedLock->mtx);
        if (!m_device) {
            m_ready = false;
            return false;
        }
        HRESULT devReason = m_device->GetDeviceRemovedReason();
        if (FAILED(devReason)) {
            std::cerr << "[D3D11] GetDeviceRemovedReason failed: 0x"
                      << std::hex << static_cast<unsigned long>(devReason)
                      << std::dec << std::endl;
            m_ready = false;
            return false;
        }

        const bool hdrActive = (params.hdrTransfer != HdrTransfer::None);
        const bool colorAdjActive = !params.colorAdjust.isNeutral();
        if (frame->format == AV_PIX_FMT_D3D11 && frame->data[0] &&
            !hdrActive && !colorAdjActive &&
            (srcW > 3840 || srcH > 2160) &&
            targetW < srcW && targetH < srcH) {
            if (tryVideoProcessorDownscale(frame, srcW, srcH, targetW, targetH)) {
                m_hasCachedShaderFrame = false;
                outDirectTex = m_vpOutSdlTex;
                outWidth = targetW;
                outHeight = targetH;
                return true;
            }
        }
        if (frame->format == AV_PIX_FMT_D3D11 && frame->data[0] &&
            !hdrActive && !colorAdjActive && targetW == srcW && targetH == srcH) {
            auto* decTex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
            const UINT sliceIdx = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
            D3D11_TEXTURE2D_DESC decDesc{};
            decTex->GetDesc(&decDesc);
            if (decDesc.Format == DXGI_FORMAT_NV12 &&
                static_cast<int>(decDesc.Width) == srcW &&
                static_cast<int>(decDesc.Height) == srcH) {
                if (!ensureDirectNv12Output(srcW, srcH, frameColorspace(frame, srcW, srcH))) {
                    return false;
                }
                m_context->CopySubresourceRegion(m_directNv12Tex, 0, 0, 0, 0, decTex, sliceIdx, nullptr);
                m_hasCachedShaderFrame = false;
                outDirectTex = m_directNv12SdlTex;
                outWidth = srcW;
                outHeight = srcH;
                return true;
            }
        }

        ShaderInputBinding input{};
        if (!prepareShaderInput(frame, input)) {
            return false;
        }

        ShaderParams cbData{};
        fillShaderConstants(frame, params, input, cbData);
        m_cachedInput = input;
        m_cachedCbData = cbData;
        m_cachedTargetW = targetW;
        m_cachedTargetH = targetH;
        m_hasCachedShaderFrame = true;
        outWidth = targetW;
        outHeight = targetH;
        return true;
    }

    // Draws the cached shader frame directly into SDL3's currently active render target
    // (swapchain backbuffer RTV) at viewport (vpX, vpY, vpW, vpH), eliminating both
    // m_shaderOutTex and SDL_RenderTexture fullscreen copy overhead.
    bool drawCachedToCurrentTarget(float vpX, float vpY, float vpW, float vpH) {
        if (!m_ready || !m_hasCachedShaderFrame || vpW <= 0.0f || vpH <= 0.0f) {
            return false;
        }
        std::lock_guard<std::recursive_mutex> lk(m_sharedLock->mtx);
        if (!m_device || FAILED(m_device->GetDeviceRemovedReason())) {
            m_ready = false;
            return false;
        }

        SDL_FlushRenderer(m_renderer);
        SavedD3D11State saved{};
        saveD3D11State(saved);
        if (!saved.rtvs[0]) {
            restoreD3D11State(saved);
            return false;
        }

        D3D11_MAPPED_SUBRESOURCE mappedCb{};
        if (SUCCEEDED(m_context->Map(m_constBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb))) {
            std::memcpy(mappedCb.pData, &m_cachedCbData, sizeof(m_cachedCbData));
            m_context->Unmap(m_constBuffer, 0);
        }

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = vpX;
        vp.TopLeftY = vpY;
        vp.Width = vpW;
        vp.Height = vpH;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;

        ID3D11RenderTargetView* rtvs[1] = {saved.rtvs[0]};
        ID3D11ShaderResourceView* srvs[5] = {
            m_cachedInput.srv0, m_cachedInput.srv1, m_cachedInput.srv2,
            m_cachedInput.bufSrv, m_hdrLutSrv
        };
        ID3D11Buffer* cbs[1] = {m_constBuffer};
        ID3D11SamplerState* samplers[1] = {m_linearSampler};

        m_context->OMSetRenderTargets(1, rtvs, nullptr);
        m_context->OMSetBlendState(m_opaqueBlend, nullptr, 0xFFFFFFFF);
        m_context->RSSetState(m_rasterState);
        m_context->RSSetViewports(1, &vp);
        m_context->IASetInputLayout(nullptr);
        m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_context->VSSetShader(m_vs, nullptr, 0);
        m_context->PSSetShader(m_ps, nullptr, 0);
        m_context->PSSetConstantBuffers(0, 1, cbs);
        m_context->PSSetSamplers(0, 1, samplers);
        m_context->PSSetShaderResources(0, 5, srvs);

        m_context->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrvs[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
        m_context->PSSetShaderResources(0, 5, nullSrvs);

        restoreD3D11State(saved);
        return true;
    }

    // Fallback: draws cached shader frame into m_shaderOutSdlTex if direct RTV capture fails.
    bool renderCachedToShaderTexture(SDL_Texture*& outTexture, int& outWidth, int& outHeight) {
        outTexture = nullptr;
        outWidth = 0;
        outHeight = 0;
        if (!m_ready || !m_hasCachedShaderFrame) {
            return false;
        }
        std::lock_guard<std::recursive_mutex> lk(m_sharedLock->mtx);
        if (!ensureShaderOutput(m_cachedTargetW, m_cachedTargetH)) {
            return false;
        }
        SDL_FlushRenderer(m_renderer);
        SavedD3D11State saved{};
        saveD3D11State(saved);

        D3D11_MAPPED_SUBRESOURCE mappedCb{};
        if (SUCCEEDED(m_context->Map(m_constBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb))) {
            std::memcpy(mappedCb.pData, &m_cachedCbData, sizeof(m_cachedCbData));
            m_context->Unmap(m_constBuffer, 0);
        }

        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<FLOAT>(m_cachedTargetW),
                          static_cast<FLOAT>(m_cachedTargetH), 0.0f, 1.0f};
        ID3D11RenderTargetView* rtvs[1] = {m_shaderOutRtv};
        ID3D11ShaderResourceView* srvs[5] = {
            m_cachedInput.srv0, m_cachedInput.srv1, m_cachedInput.srv2,
            m_cachedInput.bufSrv, m_hdrLutSrv
        };
        ID3D11Buffer* cbs[1] = {m_constBuffer};
        ID3D11SamplerState* samplers[1] = {m_linearSampler};

        m_context->OMSetRenderTargets(1, rtvs, nullptr);
        m_context->OMSetBlendState(m_opaqueBlend, nullptr, 0xFFFFFFFF);
        m_context->RSSetState(m_rasterState);
        m_context->RSSetViewports(1, &vp);
        m_context->IASetInputLayout(nullptr);
        m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_context->VSSetShader(m_vs, nullptr, 0);
        m_context->PSSetShader(m_ps, nullptr, 0);
        m_context->PSSetConstantBuffers(0, 1, cbs);
        m_context->PSSetSamplers(0, 1, samplers);
        m_context->PSSetShaderResources(0, 5, srvs);

        m_context->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrvs[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
        m_context->PSSetShaderResources(0, 5, nullSrvs);
        restoreD3D11State(saved);

        outTexture = m_shaderOutSdlTex;
        outWidth = m_cachedTargetW;
        outHeight = m_cachedTargetH;
        return true;
    }

    // Processes an AVFrame (D3D11 hardware surface OR CPU YUV420P/NV12/P010LE/YUV420P10LE)
    // completely on the GPU into an SDL_Texture* ready for SDL_RenderTexture().
    bool processFrame(const AVFrame* frame,
                      const D3D11RenderParams& params,
                      SDL_Texture*& outTexture,
                      int& outWidth,
                      int& outHeight) {
        outTexture = nullptr;
        outWidth = 0;
        outHeight = 0;
        if (!m_ready || !frame || frame->width <= 0 || frame->height <= 0) {
            return false;
        }

        const int srcW = frame->width;
        const int srcH = frame->height;
        const int targetW = (params.targetWidth > 0) ? params.targetWidth : srcW;
        const int targetH = (params.targetHeight > 0) ? params.targetHeight : srcH;

        std::lock_guard<std::recursive_mutex> lk(m_sharedLock->mtx);
        if (!m_device) {
            m_ready = false;
            return false;
        }
        HRESULT devReason = m_device->GetDeviceRemovedReason();
        if (FAILED(devReason)) {
            std::cerr << "[D3D11] GetDeviceRemovedReason failed: 0x"
                      << std::hex << static_cast<unsigned long>(devReason)
                      << std::dec << std::endl;
            m_ready = false;
            return false;
        }

        // Fast zero-shader path: unpadded SDR HW NV12 frame with neutral color controls.
        const bool hdrActive = (params.hdrTransfer != HdrTransfer::None);
        const bool colorAdjActive = !params.colorAdjust.isNeutral();
        if (frame->format == AV_PIX_FMT_D3D11 && frame->data[0] &&
            !hdrActive && !colorAdjActive &&
            (srcW > 3840 || srcH > 2160) &&
            targetW < srcW && targetH < srcH) {
            if (tryVideoProcessorDownscale(frame, srcW, srcH, targetW, targetH)) {
                m_hasCachedShaderFrame = false;
                outTexture = m_vpOutSdlTex;
                outWidth = targetW;
                outHeight = targetH;
                return true;
            }
        }
        if (frame->format == AV_PIX_FMT_D3D11 && frame->data[0] &&
            !hdrActive && !colorAdjActive && targetW == srcW && targetH == srcH) {
            auto* decTex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
            const UINT sliceIdx = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
            D3D11_TEXTURE2D_DESC decDesc{};
            decTex->GetDesc(&decDesc);
            if (decDesc.Format == DXGI_FORMAT_NV12 &&
                static_cast<int>(decDesc.Width) == srcW &&
                static_cast<int>(decDesc.Height) == srcH) {
                if (!ensureDirectNv12Output(srcW, srcH, frameColorspace(frame, srcW, srcH))) {
                    return false;
                }
                m_context->CopySubresourceRegion(m_directNv12Tex, 0, 0, 0, 0, decTex, sliceIdx, nullptr);
                outTexture = m_directNv12SdlTex;
                outWidth = srcW;
                outHeight = srcH;
                return true;
            }
        }

        // Shader path: handles padded D3D11VA NV12/P010, YUV420P10LE (libdav1d AV1 HDR),
        // P010LE, NV12, and YUV420P/YUVJ420P with full BT.2390 / HLG / ColorAdjust on GPU.
        ShaderInputBinding input{};
        if (!prepareShaderInput(frame, input)) {
            return false;
        }

        if (!ensureShaderOutput(targetW, targetH)) {
            return false;
        }

        // Flush any batched SDL draw commands before borrowing the immediate context.
        SDL_FlushRenderer(m_renderer);

        ShaderParams cbData{};
        fillShaderConstants(frame, params, input, cbData);

        // Save D3D11 immediate context pipeline state touched by our pass so SDL3's
        // internal renderer state cache remains consistent.
        SavedD3D11State saved{};
        saveD3D11State(saved);

        D3D11_MAPPED_SUBRESOURCE mappedCb{};
        if (SUCCEEDED(m_context->Map(m_constBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb))) {
            std::memcpy(mappedCb.pData, &cbData, sizeof(cbData));
            m_context->Unmap(m_constBuffer, 0);
        }

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = static_cast<FLOAT>(targetW);
        vp.Height = static_cast<FLOAT>(targetH);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;

        ID3D11RenderTargetView* rtvs[1] = {m_shaderOutRtv};
        ID3D11ShaderResourceView* srvs[5] = {input.srv0, input.srv1, input.srv2, input.bufSrv, m_hdrLutSrv};
        ID3D11Buffer* cbs[1] = {m_constBuffer};
        ID3D11SamplerState* samplers[1] = {m_linearSampler};

        m_context->OMSetRenderTargets(1, rtvs, nullptr);
        m_context->OMSetBlendState(m_opaqueBlend, nullptr, 0xFFFFFFFF);
        m_context->RSSetState(m_rasterState);
        m_context->RSSetViewports(1, &vp);
        m_context->IASetInputLayout(nullptr);
        m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_context->VSSetShader(m_vs, nullptr, 0);
        m_context->PSSetShader(m_ps, nullptr, 0);
        m_context->PSSetConstantBuffers(0, 1, cbs);
        m_context->PSSetSamplers(0, 1, samplers);
        m_context->PSSetShaderResources(0, 5, srvs);

        m_context->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrvs[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
        m_context->PSSetShaderResources(0, 5, nullSrvs);

        restoreD3D11State(saved);

        outTexture = m_shaderOutSdlTex;
        outWidth = targetW;
        outHeight = targetH;
        return true;
    }

private:
    struct alignas(16) ShaderParams {
        float uvMaxX;
        float uvMaxY;
        float chromaMaxX;
        float chromaMaxY;

        float lumaTexelX;
        float lumaTexelY;
        float chromaTexelX;
        float chromaTexelY;

        float inputMode;   // 0 = 2-plane (Y, UV), 1 = 3-plane (Y, U, V)
        float codeScale;   // 1.0 for 8-bit & P010, 65535/1023 for YUV420P10LE
        float yZero;
        float yScale;

        float uvCenter;
        float uvScale;
        float colorStd;    // 0 = BT.601, 1 = BT.709, 2 = BT.2020
        float hdrMode;     // 0 = SDR, 1 = PQ, 2 = HLG

        float pqSrcPeak;
        float maxLum;
        float ks;
        float dstPeakNits;

        float hlgSrcPeakNits;
        float hlgGammaMinusOne;
        float colorAdjActive;
        float saturation;

        float scaleR;
        float scaleG;
        float scaleB;
        float _pad0;

        float offsetR;
        float offsetG;
        float offsetB;
        float _pad1;

        uint32_t useBufferMode;   // 0 = Texture2D, 1 = ByteAddressBuffer (3p), 2 = ByteAddressBuffer (2p)
        uint32_t yRowPitchBytes;
        uint32_t uByteOffset;
        uint32_t vByteOffset;

        uint32_t cRowPitchBytes;
        uint32_t srcWidth;
        uint32_t srcHeight;
        uint32_t bytesPerComponent; // 1 = 8-bit, 2 = 16-bit
    };

    struct ShaderInputBinding {
        ID3D11ShaderResourceView* srv0 = nullptr;
        ID3D11ShaderResourceView* srv1 = nullptr;
        ID3D11ShaderResourceView* srv2 = nullptr;
        ID3D11ShaderResourceView* bufSrv = nullptr;
        int texW = 0;
        int texH = 0;
        int chromaW = 0;
        int chromaH = 0;
        bool threePlane = false;
        bool tenBitUpper = false;  // P010 / P010LE
        bool tenBitLower = false;  // YUV420P10LE
        uint32_t useBufferMode = 0;
        uint32_t yRowPitchBytes = 0;
        uint32_t uByteOffset = 0;
        uint32_t vByteOffset = 0;
        uint32_t cRowPitchBytes = 0;
        uint32_t bytesPerComponent = 1;
    };

    struct SavedD3D11State {
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11BlendState* blendState = nullptr;
        FLOAT blendFactor[4]{};
        UINT sampleMask = 0xFFFFFFFF;
        ID3D11RasterizerState* rasterState = nullptr;
        UINT numViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        ID3D11InputLayout* inputLayout = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ID3D11VertexShader* vs = nullptr;
        ID3D11PixelShader* ps = nullptr;
        ID3D11ShaderResourceView* psSrvs[5]{};
        ID3D11SamplerState* psSamplers[1]{};
        ID3D11Buffer* psCbs[1]{};
    };

    using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*,
                                          LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

    SDL_Renderer* m_renderer = nullptr;
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    std::shared_ptr<D3D11SharedDeviceLock> m_sharedLock;

    HMODULE m_compilerDll = nullptr;
    D3DCompileFn m_d3dCompile = nullptr;
    bool m_ready = false;

    // Shared pipeline state objects
    ID3D11VertexShader* m_vs = nullptr;
    ID3D11PixelShader* m_ps = nullptr;
    ID3D11Buffer* m_constBuffer = nullptr;
    ID3D11SamplerState* m_linearSampler = nullptr;
    ID3D11BlendState* m_opaqueBlend = nullptr;
    ID3D11RasterizerState* m_rasterState = nullptr;
    ID3D11Texture2D* m_hdrLutTex = nullptr;
    ID3D11ShaderResourceView* m_hdrLutSrv = nullptr;

    // HW D3D11VA intermediate copy texture (single slice with SRV bind flag)
    ID3D11Texture2D* m_hwCopyTex = nullptr;
    ID3D11ShaderResourceView* m_hwCopySrvY = nullptr;
    ID3D11ShaderResourceView* m_hwCopySrvUv = nullptr;
    int m_hwCopyW = 0;
    int m_hwCopyH = 0;
    DXGI_FORMAT m_hwCopyFmt = DXGI_FORMAT_UNKNOWN;

    // Double-buffered linear dynamic buffers (Map WRITE_DISCARD renames internally)
    // for CPU planar/semi-planar frames: eliminates Intel D3D11 Tex2D stalls while saving 33% RAM.
    ID3D11Buffer* m_dynBuf[2]{};
    ID3D11ShaderResourceView* m_dynBufSrv[2]{};
    uint32_t m_dynBufSizeBytes = 0;
    int m_dynBufIndex = 0;

    // Direct NV12 zero-shader output
    ID3D11Texture2D* m_directNv12Tex = nullptr;
    SDL_Texture* m_directNv12SdlTex = nullptr;

    // Cached shader frame for direct-to-backbuffer rendering & pause redraws
    ShaderInputBinding m_cachedInput{};
    ShaderParams m_cachedCbData{};
    int m_cachedTargetW = 0;
    int m_cachedTargetH = 0;
    bool m_hasCachedShaderFrame = false;

    // Persistent single helper thread to split 4K 10-bit WC uploads across 2 cores
    struct UploadSubJob {
        uint8_t* yDst = nullptr;
        uint32_t yDstPitch = 0;
        const uint8_t* ySrc = nullptr;
        int ySrcStride = 0;
        int yRowBytes = 0;
        int yRows = 0;
        uint8_t* uDst = nullptr;
        uint32_t cDstPitch = 0;
        const uint8_t* uSrc = nullptr;
        int uSrcStride = 0;
        int cRowBytes = 0;
        int cRows = 0;
        bool hasV = false;
        uint8_t* vDst = nullptr;
        const uint8_t* vSrc = nullptr;
        int vSrcStride = 0;
    };
    std::thread m_uploadWorker;
    std::mutex m_uploadMtx;
    std::condition_variable m_uploadCv;
    bool m_uploadWorkerStarted = false;
    bool m_uploadWorkerQuit = false;
    bool m_uploadJobPending = false;
    std::atomic<bool> m_uploadJobDone{true};
    UploadSubJob m_uploadJob{};
    uint64_t m_profCount = 0;
    uint64_t m_profMapUs = 0;
    uint64_t m_profCopyUs = 0;
    uint64_t m_profWaitUs = 0;
    uint64_t m_profUnmapUs = 0;
    std::atomic<uint64_t> m_profWorkerUs{0};
    int m_directNv12W = 0;
    int m_directNv12H = 0;
    SDL_Colorspace m_directNv12Cs = SDL_COLORSPACE_BT709_LIMITED;

    // GPU shader output BGRA8 render-target wrapped by SDL_Texture
    ID3D11Texture2D* m_shaderOutTex = nullptr;
    ID3D11RenderTargetView* m_shaderOutRtv = nullptr;
    SDL_Texture* m_shaderOutSdlTex = nullptr;
    int m_shaderOutW = 0;
    int m_shaderOutH = 0;

    // Hardware D3D11 VideoProcessor downscale path for >4K SDR HW surfaces
    ID3D11VideoDevice* m_videoDevice = nullptr;
    ID3D11VideoContext* m_videoContext = nullptr;
    ID3D11VideoProcessorEnumerator* m_videoEnum = nullptr;
    ID3D11VideoProcessor* m_videoProcessor = nullptr;
    ID3D11Texture2D* m_vpOutTex = nullptr;
    ID3D11VideoProcessorOutputView* m_vpOutView = nullptr;
    SDL_Texture* m_vpOutSdlTex = nullptr;
    int m_vpSrcW = 0;
    int m_vpSrcH = 0;
    int m_vpDstW = 0;
    int m_vpDstH = 0;
    bool m_vpFailed = false;

    bool loadD3DCompile() {
        m_compilerDll = LoadLibraryA("d3dcompiler_47.dll");
        if (!m_compilerDll) {
            m_compilerDll = LoadLibraryA("d3dcompiler_43.dll");
        }
        if (!m_compilerDll) {
            return false;
        }
        m_d3dCompile = reinterpret_cast<D3DCompileFn>(
            reinterpret_cast<void*>(GetProcAddress(m_compilerDll, "D3DCompile")));
        return m_d3dCompile != nullptr;
    }

    static SDL_Colorspace frameColorspace(const AVFrame* frame, int w, int h) {
        if (!frame) {
            return SDL_COLORSPACE_BT709_LIMITED;
        }
        const bool full = (frame->color_range == AVCOL_RANGE_JPEG);
        switch (frame->colorspace) {
        case AVCOL_SPC_BT709:
            return full ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
            return full ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED;
        default:
            return (w >= 1280 || h >= 720)
                       ? (full ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED)
                       : (full ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED);
        }
    }

    bool createPipelineResources() {
        static const char kShaderSrc[] = R"(
cbuffer Params : register(b0) {
    float4 uTexBounds;      // uvMaxX, uvMaxY, chromaMaxX, chromaMaxY
    float4 uTexelSizes;     // lumaTexelX, lumaTexelY, chromaTexelX, chromaTexelY
    float4 uInputCfg;       // inputMode (0=2p, 1=3p), codeScale, yZero, yScale
    float4 uChromaCfg;      // uvCenter, uvScale, colorStd (0=601,1=709,2=2020), hdrMode (0=SDR,1=PQ,2=HLG)
    float4 uHdrCfg;         // pqSrcPeak, maxLum, ks, dstPeakNits
    float4 uHlgColorCfg;    // hlgSrcPeakNits, hlgGammaMinusOne, colorAdjActive, saturation
    float4 uAdjScale;       // scaleR, scaleG, scaleB, pad
    float4 uAdjOffset;      // offsetR, offsetG, offsetB, pad
    uint4  uBufInfo;        // useBufferMode, yRowPitchBytes, uByteOffset, vByteOffset
    uint4  uBufDims;        // cRowPitchBytes, srcWidth, srcHeight, bytesPerComponent
};

Texture2D<float4> tY   : register(t0);
Texture2D<float4> tUV  : register(t1);
Texture2D<float4> tV   : register(t2);
ByteAddressBuffer bPlanes : register(t3);
Texture2D<float>  tHdrLut : register(t4);
SamplerState sLinear   : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    o.uv = uv;
    return o;
}

static const float kPqInvM1 = 16384.0f / 2610.0f;
static const float kPqInvM2 = 4096.0f / (2523.0f * 128.0f);
static const float kPqC1 = 3424.0f / 4096.0f;
static const float kPqC2 = (2413.0f * 32.0f) / 4096.0f;
static const float kPqC3 = (2392.0f * 32.0f) / 4096.0f;

float pqEotf(float e) {
    if (e <= 0.0f) return 0.0f;
    if (e >= 1.0f) return 1.0f;
    return tHdrLut.SampleLevel(sLinear, float2(sqrt(e), 0.25f), 0.0f);
}

float hlgInverseOetf(float e) {
    if (e <= 0.0f) return 0.0f;
    if (e <= 0.5f) return (e * e) * (1.0f / 3.0f);
    return (exp((e - 0.55991073f) / 0.17883277f) + 0.28466892f) * (1.0f / 12.0f);
}

float3 hlgInvOetf3(float3 c) {
    return float3(hlgInverseOetf(c.r), hlgInverseOetf(c.g), hlgInverseOetf(c.b));
}

float bt709Oetf(float l) {
    if (l <= 0.0f) return 0.0f;
    if (l >= 1.0f) return 1.0f;
    if (l < 0.018f) return 4.5f * l;
    return tHdrLut.SampleLevel(sLinear, float2(sqrt(l), 0.75f), 0.0f);
}

float3 bt2020ToBt709(float3 c) {
    float r7 = c.r + (-0.587641f) * (c.g - c.r) + (-0.072850f) * (c.b - c.r);
    float g7 = c.g + (-0.124550f) * (c.r - c.g) + (-0.008349f) * (c.b - c.g);
    float b7 = c.b + (-0.018151f) * (c.r - c.b) + (-0.100579f) * (c.g - c.b);
    return float3(r7, g7, b7);
}

float3 desaturateIntoRange(float3 c) {
    const float kEps = 1e-6f;
    float luma = 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
    float lc = max(luma, 0.0f);
    float minc = min(c.r, min(c.g, c.b));
    float maxc = max(c.r, max(c.g, c.b));
    float sLo = min(lc / max(lc - minc, kEps), 1.0f);
    float sHi = min((1.0f - lc) / max(maxc - lc, kEps), 1.0f);
    float s = clamp(min(sLo, sHi), 0.0f, 1.0f);
    return saturate(lc + (c - lc) * s);
}

float loadBufSample1(uint byteOff, uint bpc) {
    uint aligned = byteOff & ~3u;
    uint word = bPlanes.Load(aligned);
    if (bpc > 1u) {
        uint val = ((byteOff & 2u) != 0u) ? (word >> 16) : (word & 0xFFFFu);
        return float(val) * (1.0f / 65535.0f);
    } else {
        uint shift = (byteOff & 3u) * 8u;
        return float((word >> shift) & 0xFFu) * (1.0f / 255.0f);
    }
}

float2 loadBufSample2(uint byteOff, uint bpc) {
    uint aligned = byteOff & ~3u;
    if (bpc > 1u) {
        // P010LE: 4 bytes per UV pixel; if row pitch is 4-aligned it sits in one Load!
        uint w0 = bPlanes.Load(aligned);
        if ((byteOff & 2u) == 0u) {
            return float2(float(w0 & 0xFFFFu), float(w0 >> 16)) * (1.0f / 65535.0f);
        }
        uint w1 = bPlanes.Load(aligned + 4u);
        return float2(float(w0 >> 16), float(w1 & 0xFFFFu)) * (1.0f / 65535.0f);
    } else {
        float c0 = loadBufSample1(byteOff, 1u);
        float c1 = loadBufSample1(byteOff + 1u, 1u);
        return float2(c0, c1);
    }
}

float2 loadBufPairH1(uint rowByteOff, int x0, int x1, uint bpc) {
    if (bpc > 1u) {
        if (x1 == x0 + 1 && (x0 & 1) == 0) {
            uint w = bPlanes.Load(rowByteOff + uint(x0) * 2u);
            return float2(float(w & 0xFFFFu), float(w >> 16)) * (1.0f / 65535.0f);
        }
        return float2(loadBufSample1(rowByteOff + uint(x0) * 2u, 2u),
                      loadBufSample1(rowByteOff + uint(x1) * 2u, 2u));
    } else {
        if (x1 == x0 + 1) {
            uint off0 = rowByteOff + uint(x0);
            uint byteInWord = off0 & 3u;
            if (byteInWord <= 2u) {
                uint w = bPlanes.Load(off0 & ~3u);
                uint sh = byteInWord * 8u;
                return float2(float((w >> sh) & 0xFFu), float((w >> (sh + 8u)) & 0xFFu)) * (1.0f / 255.0f);
            }
        }
        return float2(loadBufSample1(rowByteOff + uint(x0), 1u),
                      loadBufSample1(rowByteOff + uint(x1), 1u));
    }
}

float sampleBufBilinear1(uint baseOff, uint pitch, int w, int h, float2 uv, uint bpc) {
    float2 pos = uv * float2(w, h) - 0.5f;
    int2 p0 = int2(floor(pos));
    float2 f = saturate(pos - float2(p0));
    int x0 = clamp(p0.x, 0, w - 1);
    int x1 = clamp(p0.x + 1, 0, w - 1);
    int y0 = clamp(p0.y, 0, h - 1);
    int y1 = clamp(p0.y + 1, 0, h - 1);
    uint r0 = baseOff + uint(y0) * pitch;
    uint r1 = baseOff + uint(y1) * pitch;
    float2 r0p = loadBufPairH1(r0, x0, x1, bpc);
    float2 r1p = loadBufPairH1(r1, x0, x1, bpc);
    return lerp(lerp(r0p.x, r0p.y, f.x), lerp(r1p.x, r1p.y, f.x), f.y);
}

float2 sampleBufBilinear2(uint baseOff, uint pitch, int cw, int ch, float2 uv, uint bpc) {
    float2 pos = uv * float2(cw, ch) - 0.5f;
    int2 p0 = int2(floor(pos));
    float2 f = saturate(pos - float2(p0));
    int x0 = clamp(p0.x, 0, cw - 1);
    int x1 = clamp(p0.x + 1, 0, cw - 1);
    int y0 = clamp(p0.y, 0, ch - 1);
    int y1 = clamp(p0.y + 1, 0, ch - 1);
    uint stride = bpc * 2u;
    uint r0 = baseOff + uint(y0) * pitch;
    uint r1 = baseOff + uint(y1) * pitch;
    float2 s00 = loadBufSample2(r0 + uint(x0) * stride, bpc);
    float2 s10 = loadBufSample2(r0 + uint(x1) * stride, bpc);
    float2 s01 = loadBufSample2(r1 + uint(x0) * stride, bpc);
    float2 s11 = loadBufSample2(r1 + uint(x1) * stride, bpc);
    return lerp(lerp(s00, s10, f.x), lerp(s01, s11, f.x), f.y);
}

float4 PSMain(VSOut inp) : SV_Target {
    float ySample;
    float2 cbcr;
    if (uBufInfo.x > 0u) {
        int sw = int(uBufDims.y);
        int sh = int(uBufDims.z);
        int cw = (sw + 1) / 2;
        int ch = (sh + 1) / 2;
        uint bpc = uBufDims.w;
        ySample = sampleBufBilinear1(0u, uBufInfo.y, sw, sh, inp.uv, bpc) * uInputCfg.y;
        if (uBufInfo.x == 1u) {
            float uS = sampleBufBilinear1(uBufInfo.z, uBufDims.x, cw, ch, inp.uv, bpc) * uInputCfg.y;
            float vS = sampleBufBilinear1(uBufInfo.w, uBufDims.x, cw, ch, inp.uv, bpc) * uInputCfg.y;
            cbcr = float2(uS, vS);
        } else {
            cbcr = sampleBufBilinear2(uBufInfo.z, uBufDims.x, cw, ch, inp.uv, bpc) * uInputCfg.y;
        }
    } else {
        float2 uvY = clamp(inp.uv * uTexBounds.xy,
                           0.5f * uTexelSizes.xy,
                           uTexBounds.xy - 0.5f * uTexelSizes.xy);
        float2 uvC = clamp(inp.uv * uTexBounds.zw,
                           0.5f * uTexelSizes.zw,
                           uTexBounds.zw - 0.5f * uTexelSizes.zw);

        ySample = tY.SampleLevel(sLinear, uvY, 0.0f).r * uInputCfg.y;
        if (uInputCfg.x < 0.5f) {
            cbcr = tUV.SampleLevel(sLinear, uvC, 0.0f).rg * uInputCfg.y;
        } else {
            float uSample = tUV.SampleLevel(sLinear, uvC, 0.0f).r * uInputCfg.y;
            float vSample = tV.SampleLevel(sLinear, uvC, 0.0f).r * uInputCfg.y;
            cbcr = float2(uSample, vSample);
        }
    }

    float yn = (ySample - uInputCfg.z) * uInputCfg.w;
    float cb = (cbcr.x - uChromaCfg.x) * uChromaCfg.y;
    float cr = (cbcr.y - uChromaCfg.x) * uChromaCfg.y;

    float3 rgb;
    if (uChromaCfg.z > 1.5f) {
        // BT.2020
        rgb = saturate(float3(
            yn + 1.474600f * cr,
            yn - 0.164553f * cb - 0.571353f * cr,
            yn + 1.881400f * cb));
    } else if (uChromaCfg.z > 0.5f) {
        // BT.709
        rgb = saturate(float3(
            yn + 1.574800f * cr,
            yn - 0.187324f * cb - 0.468124f * cr,
            yn + 1.855600f * cb));
    } else {
        // BT.601
        rgb = saturate(float3(
            yn + 1.402000f * cr,
            yn - 0.344136f * cb - 0.714136f * cr,
            yn + 1.772000f * cb));
    }

    if (uChromaCfg.w > 0.5f) {
        if (uChromaCfg.w < 1.5f) {
            // PQ HDR10 / HDR10+ / PQ
            float maxCode = max(rgb.r, max(rgb.g, rgb.b));
            if (maxCode <= 1e-6f) {
                rgb = float3(0.0f, 0.0f, 0.0f);
            } else {
                float3 linNits = float3(pqEotf(rgb.r), pqEotf(rgb.g), pqEotf(rgb.b)) * 10000.0f;
                float lMax = max(linNits.r, max(linNits.g, linNits.b));
                float pqSrc = max(uHdrCfg.x, 1e-6f);
                float maxLum = uHdrCfg.y;
                float ks = uHdrCfg.z;
                float dstPeak = uHdrCfg.w;
                float gain = 1.0f / dstPeak;
                if (maxLum < 1.0f) {
                    float e1 = min(maxCode / pqSrc, 1.0f);
                    if (e1 > ks) {
                        float t = (e1 - ks) / max(1.0f - ks, 1e-5f);
                        float t2 = t * t;
                        float t3 = t2 * t;
                        float e2 = (2.0f * t3 - 3.0f * t2 + 1.0f) * ks +
                                   (t3 - 2.0f * t2 + t) * (1.0f - ks) +
                                   (-2.0f * t3 + 3.0f * t2) * maxLum;
                        float mapped = min(pqEotf(e2 * pqSrc) * 10000.0f, dstPeak);
                        gain = (mapped / max(lMax, 1e-5f)) / dstPeak;
                    }
                } else {
                    gain = min(lMax, dstPeak) / max(lMax * dstPeak, 1e-5f);
                }
                rgb = linNits * gain;
            }
        } else {
            // HLG
            float3 scene = hlgInvOetf3(rgb);
            float ys = 0.2627f * scene.r + 0.6780f * scene.g + 0.0593f * scene.b;
            float scale = (ys > 1e-6f) ? pow(ys, uHlgColorCfg.y) * uHlgColorCfg.x : 0.0f;
            float3 linNits = scene * scale;
            float lMax = max(linNits.r, max(linNits.g, linNits.b));
            float dstPeak = uHdrCfg.w;
            float gain = (lMax > 1e-5f) ? (1.0f / dstPeak) : 0.0f;
            if (lMax > 1e-5f && uHdrCfg.y < 1.0f) {
                // Forward PQ normalize for BT.2390 knee on linear HLG nits
                float y = saturate(min(lMax, uHlgColorCfg.x) / 10000.0f);
                float yp = pow(y, 2610.0f / 16384.0f);
                float pqVal = pow((kPqC1 + kPqC2 * yp) / (1.0f + kPqC3 * yp),
                                  (2523.0f * 128.0f) / 4096.0f);
                float e1 = min(pqVal / max(uHdrCfg.x, 1e-6f), 1.0f);
                if (e1 > uHdrCfg.z) {
                    float t = (e1 - uHdrCfg.z) / max(1.0f - uHdrCfg.z, 1e-5f);
                    float t2 = t * t;
                    float t3 = t2 * t;
                    float e2 = (2.0f * t3 - 3.0f * t2 + 1.0f) * uHdrCfg.z +
                               (t3 - 2.0f * t2 + t) * (1.0f - uHdrCfg.z) +
                               (-2.0f * t3 + 3.0f * t2) * uHdrCfg.y;
                    float mapped = min(pqEotf(e2 * uHdrCfg.x) * 10000.0f, dstPeak);
                    gain = (mapped / lMax) / dstPeak;
                }
            }
            rgb = linNits * gain;
        }

        if (uChromaCfg.z > 1.5f) {
            rgb = bt2020ToBt709(rgb);
        }
        rgb = desaturateIntoRange(rgb);
        rgb = float3(bt709Oetf(rgb.r), bt709Oetf(rgb.g), bt709Oetf(rgb.b));
    }

    if (uHlgColorCfg.z > 0.5f) {
        rgb = rgb * uAdjScale.xyz + uAdjOffset.xyz;
        if (abs(uHlgColorCfg.w - 1.0f) > 0.001f) {
            float luma = 0.2126f * rgb.r + 0.7152f * rgb.g + 0.0722f * rgb.b;
            rgb = luma + (rgb - luma) * uHlgColorCfg.w;
        }
        rgb = saturate(rgb);
    }

    return float4(rgb, 1.0f);
}
)";

        const size_t srcLen = std::strlen(kShaderSrc);
        uint64_t srcHash = 14695981039346656037ull;
        for (size_t i = 0; i < srcLen; ++i) {
            srcHash ^= static_cast<unsigned char>(kShaderSrc[i]);
            srcHash *= 1099511628211ull;
        }
        std::vector<uint8_t> vsBytes;
        std::vector<uint8_t> psBytes;
        bool cacheHit = false;
        std::string cacheFilePath;
        {
            char localApp[MAX_PATH]{};
            DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", localApp, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                std::string dir = std::string(localApp) + "\\NaikAVPlayer";
                CreateDirectoryA(dir.c_str(), nullptr);
                char fname[64];
                std::snprintf(fname, sizeof(fname), "\\shader_cache_v8_%016llx.bin",
                              static_cast<unsigned long long>(srcHash));
                cacheFilePath = dir + fname;
                std::ifstream cf(cacheFilePath, std::ios::binary);
                if (cf.is_open()) {
                    uint64_t magic = 0, savedHash = 0;
                    uint32_t vsSize = 0, psSize = 0;
                    cf.read(reinterpret_cast<char*>(&magic), sizeof(magic));
                    cf.read(reinterpret_cast<char*>(&savedHash), sizeof(savedHash));
                    cf.read(reinterpret_cast<char*>(&vsSize), sizeof(vsSize));
                    cf.read(reinterpret_cast<char*>(&psSize), sizeof(psSize));
                    if (cf.good() && magic == 0x4E41494B53484452ull && savedHash == srcHash &&
                        vsSize > 0 && vsSize < (1u << 20) && psSize > 0 && psSize < (1u << 20)) {
                        vsBytes.resize(vsSize);
                        psBytes.resize(psSize);
                        cf.read(reinterpret_cast<char*>(vsBytes.data()), vsSize);
                        cf.read(reinterpret_cast<char*>(psBytes.data()), psSize);
                        cacheHit = cf.good();
                    }
                }
            }
        }

        HRESULT hr = S_OK;
        if (!cacheHit) {
            ID3DBlob* vsBlob = nullptr;
            ID3DBlob* psBlob = nullptr;
            ID3DBlob* errBlob = nullptr;
            hr = m_d3dCompile(kShaderSrc, srcLen, "NaikYuvShader.hlsl",
                              nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsBlob, &errBlob);
            if (errBlob) {
                errBlob->Release();
                errBlob = nullptr;
            }
            if (FAILED(hr) || !vsBlob) {
                return false;
            }

            hr = m_d3dCompile(kShaderSrc, srcLen, "NaikYuvShader.hlsl",
                              nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psBlob, &errBlob);
            if (errBlob) {
                errBlob->Release();
                errBlob = nullptr;
            }
            if (FAILED(hr) || !psBlob) {
                vsBlob->Release();
                return false;
            }

            vsBytes.assign(static_cast<const uint8_t*>(vsBlob->GetBufferPointer()),
                           static_cast<const uint8_t*>(vsBlob->GetBufferPointer()) + vsBlob->GetBufferSize());
            psBytes.assign(static_cast<const uint8_t*>(psBlob->GetBufferPointer()),
                           static_cast<const uint8_t*>(psBlob->GetBufferPointer()) + psBlob->GetBufferSize());
            vsBlob->Release();
            psBlob->Release();

            if (!cacheFilePath.empty()) {
                std::ofstream cf(cacheFilePath, std::ios::binary | std::ios::trunc);
                if (cf.is_open()) {
                    const uint64_t magic = 0x4E41494B53484452ull;
                    const uint32_t vsSize = static_cast<uint32_t>(vsBytes.size());
                    const uint32_t psSize = static_cast<uint32_t>(psBytes.size());
                    cf.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
                    cf.write(reinterpret_cast<const char*>(&srcHash), sizeof(srcHash));
                    cf.write(reinterpret_cast<const char*>(&vsSize), sizeof(vsSize));
                    cf.write(reinterpret_cast<const char*>(&psSize), sizeof(psSize));
                    cf.write(reinterpret_cast<const char*>(vsBytes.data()), vsSize);
                    cf.write(reinterpret_cast<const char*>(psBytes.data()), psSize);
                }
            }
        }

        hr = m_device->CreateVertexShader(vsBytes.data(), vsBytes.size(), nullptr, &m_vs);
        if (FAILED(hr) || !m_vs) {
            return false;
        }

        hr = m_device->CreatePixelShader(psBytes.data(), psBytes.size(), nullptr, &m_ps);
        if (FAILED(hr) || !m_ps) {
            return false;
        }

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(ShaderParams);
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(m_device->CreateBuffer(&cbDesc, nullptr, &m_constBuffer))) {
            return false;
        }

        D3D11_SAMPLER_DESC sampDesc{};
        sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(m_device->CreateSamplerState(&sampDesc, &m_linearSampler))) {
            return false;
        }

        D3D11_BLEND_DESC blendDesc{};
        blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(m_device->CreateBlendState(&blendDesc, &m_opaqueBlend))) {
            return false;
        }

        D3D11_RASTERIZER_DESC rastDesc{};
        rastDesc.FillMode = D3D11_FILL_SOLID;
        rastDesc.CullMode = D3D11_CULL_NONE;
        rastDesc.DepthClipEnable = TRUE;
        if (FAILED(m_device->CreateRasterizerState(&rastDesc, &m_rasterState))) {
            return false;
        }

        // Precompute 2048x2 sqrt-warped LUT for PQ EOTF (row 0) & BT.709 OETF (row 1).
        constexpr int kLutW = 2048;
        std::vector<float> lutData(static_cast<size_t>(kLutW) * 2u);
        constexpr double kM1Inv = 16384.0 / 2610.0;
        constexpr double kM2Inv = 4096.0 / (2523.0 * 128.0);
        constexpr double kC1 = 3424.0 / 4096.0;
        constexpr double kC2 = (2413.0 * 32.0) / 4096.0;
        constexpr double kC3 = (2392.0 * 32.0) / 4096.0;
        for (int i = 0; i < kLutW; ++i) {
            const double u = static_cast<double>(i) / static_cast<double>(kLutW - 1);
            const double x = u * u;
            if (x <= 0.0) {
                lutData[i] = 0.0f;
            } else if (x >= 1.0) {
                lutData[i] = 1.0f;
            } else {
                const double p = std::pow(x, kM2Inv);
                const double num = (std::max)(p - kC1, 0.0);
                const double den = (std::max)(kC2 - kC3 * p, 1e-9);
                lutData[i] = static_cast<float>(std::pow(num / den, kM1Inv));
            }
            if (x <= 0.0) {
                lutData[kLutW + i] = 0.0f;
            } else if (x >= 1.0) {
                lutData[kLutW + i] = 1.0f;
            } else if (x < 0.018) {
                lutData[kLutW + i] = static_cast<float>(4.5 * x);
            } else {
                lutData[kLutW + i] = static_cast<float>(1.099 * std::pow(x, 0.45) - 0.099);
            }
        }
        D3D11_TEXTURE2D_DESC lutDesc{};
        lutDesc.Width = kLutW;
        lutDesc.Height = 2;
        lutDesc.MipLevels = 1;
        lutDesc.ArraySize = 1;
        lutDesc.Format = DXGI_FORMAT_R32_FLOAT;
        lutDesc.SampleDesc.Count = 1;
        lutDesc.Usage = D3D11_USAGE_IMMUTABLE;
        lutDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA lutInit{};
        lutInit.pSysMem = lutData.data();
        lutInit.SysMemPitch = static_cast<UINT>(kLutW * sizeof(float));
        if (FAILED(m_device->CreateTexture2D(&lutDesc, &lutInit, &m_hdrLutTex)) || !m_hdrLutTex) {
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC lutSrvDesc{};
        lutSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
        lutSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        lutSrvDesc.Texture2D.MipLevels = 1;
        if (FAILED(m_device->CreateShaderResourceView(m_hdrLutTex, &lutSrvDesc, &m_hdrLutSrv)) || !m_hdrLutSrv) {
            return false;
        }

        return true;
    }

    void releasePipelineResources() {
        if (m_hdrLutSrv) { m_hdrLutSrv->Release(); m_hdrLutSrv = nullptr; }
        if (m_hdrLutTex) { m_hdrLutTex->Release(); m_hdrLutTex = nullptr; }
        if (m_rasterState) { m_rasterState->Release(); m_rasterState = nullptr; }
        if (m_opaqueBlend) { m_opaqueBlend->Release(); m_opaqueBlend = nullptr; }
        if (m_linearSampler) { m_linearSampler->Release(); m_linearSampler = nullptr; }
        if (m_constBuffer) { m_constBuffer->Release(); m_constBuffer = nullptr; }
        if (m_ps) { m_ps->Release(); m_ps = nullptr; }
        if (m_vs) { m_vs->Release(); m_vs = nullptr; }
    }

    void releaseHwCopyTextures() {
        if (m_hwCopySrvUv) { m_hwCopySrvUv->Release(); m_hwCopySrvUv = nullptr; }
        if (m_hwCopySrvY) { m_hwCopySrvY->Release(); m_hwCopySrvY = nullptr; }
        if (m_hwCopyTex) { m_hwCopyTex->Release(); m_hwCopyTex = nullptr; }
        m_hwCopyW = 0;
        m_hwCopyH = 0;
        m_hwCopyFmt = DXGI_FORMAT_UNKNOWN;
    }

    void releaseDynBuffers() {
        for (int i = 0; i < 2; ++i) {
            if (m_dynBufSrv[i]) { m_dynBufSrv[i]->Release(); m_dynBufSrv[i] = nullptr; }
            if (m_dynBuf[i]) { m_dynBuf[i]->Release(); m_dynBuf[i] = nullptr; }
        }
        m_dynBufSizeBytes = 0;
        m_dynBufIndex = 0;
    }

    void releaseInputTextures() {
        releaseHwCopyTextures();
        releaseDynBuffers();
    }

    void releaseOutputTextures() {
        if (m_directNv12SdlTex) {
            SDL_DestroyTexture(m_directNv12SdlTex);
            m_directNv12SdlTex = nullptr;
        }
        if (m_directNv12Tex) {
            m_directNv12Tex->Release();
            m_directNv12Tex = nullptr;
        }
        m_directNv12W = 0;
        m_directNv12H = 0;

        if (m_shaderOutSdlTex) {
            SDL_DestroyTexture(m_shaderOutSdlTex);
            m_shaderOutSdlTex = nullptr;
        }
        if (m_shaderOutRtv) {
            m_shaderOutRtv->Release();
            m_shaderOutRtv = nullptr;
        }
        if (m_shaderOutTex) {
            m_shaderOutTex->Release();
            m_shaderOutTex = nullptr;
        }
        m_shaderOutW = 0;
        m_shaderOutH = 0;

        releaseVideoProcessorResources();
    }

    void releaseVideoProcessorResources() {
        if (m_vpOutSdlTex) {
            SDL_DestroyTexture(m_vpOutSdlTex);
            m_vpOutSdlTex = nullptr;
        }
        if (m_vpOutView) {
            m_vpOutView->Release();
            m_vpOutView = nullptr;
        }
        if (m_vpOutTex) {
            m_vpOutTex->Release();
            m_vpOutTex = nullptr;
        }
        if (m_videoProcessor) {
            m_videoProcessor->Release();
            m_videoProcessor = nullptr;
        }
        if (m_videoEnum) {
            m_videoEnum->Release();
            m_videoEnum = nullptr;
        }
        if (m_videoContext) {
            m_videoContext->Release();
            m_videoContext = nullptr;
        }
        if (m_videoDevice) {
            m_videoDevice->Release();
            m_videoDevice = nullptr;
        }
        m_vpSrcW = 0;
        m_vpSrcH = 0;
        m_vpDstW = 0;
        m_vpDstH = 0;
        m_vpFailed = false;
    }

    bool tryVideoProcessorDownscale(const AVFrame* frame,
                                    int srcW, int srcH,
                                    int dstW, int dstH) {
        if (m_vpFailed) {
            return false;
        }
        auto* decTex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        const UINT sliceIdx = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
        if (!decTex || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
            return false;
        }

        if (!m_videoDevice) {
            if (FAILED(m_device->QueryInterface(__uuidof(ID3D11VideoDevice),
                                                reinterpret_cast<void**>(&m_videoDevice))) ||
                !m_videoDevice) {
                m_vpFailed = true;
                return false;
            }
        }
        if (!m_videoContext) {
            if (FAILED(m_context->QueryInterface(__uuidof(ID3D11VideoContext),
                                                 reinterpret_cast<void**>(&m_videoContext))) ||
                !m_videoContext) {
                m_vpFailed = true;
                return false;
            }
        }

        const bool needRebuild = (!m_videoProcessor || !m_vpOutSdlTex || !m_vpOutView ||
                                  m_vpSrcW != srcW || m_vpSrcH != srcH ||
                                  m_vpDstW != dstW || m_vpDstH != dstH);
        if (needRebuild) {
            if (m_vpOutSdlTex) {
                SDL_DestroyTexture(m_vpOutSdlTex);
                m_vpOutSdlTex = nullptr;
            }
            if (m_vpOutView) {
                m_vpOutView->Release();
                m_vpOutView = nullptr;
            }
            if (m_vpOutTex) {
                m_vpOutTex->Release();
                m_vpOutTex = nullptr;
            }
            if (m_videoProcessor) {
                m_videoProcessor->Release();
                m_videoProcessor = nullptr;
            }
            if (m_videoEnum) {
                m_videoEnum->Release();
                m_videoEnum = nullptr;
            }

            D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc{};
            contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            contentDesc.InputWidth = static_cast<UINT>(srcW);
            contentDesc.InputHeight = static_cast<UINT>(srcH);
            contentDesc.OutputWidth = static_cast<UINT>(dstW);
            contentDesc.OutputHeight = static_cast<UINT>(dstH);
            contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

            if (FAILED(m_videoDevice->CreateVideoProcessorEnumerator(&contentDesc, &m_videoEnum)) ||
                !m_videoEnum) {
                m_vpFailed = true;
                return false;
            }
            if (FAILED(m_videoDevice->CreateVideoProcessor(m_videoEnum, 0, &m_videoProcessor)) ||
                !m_videoProcessor) {
                m_vpFailed = true;
                return false;
            }

            D3D11_TEXTURE2D_DESC outDesc{};
            outDesc.Width = static_cast<UINT>(dstW);
            outDesc.Height = static_cast<UINT>(dstH);
            outDesc.MipLevels = 1;
            outDesc.ArraySize = 1;
            outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            outDesc.SampleDesc.Count = 1;
            outDesc.Usage = D3D11_USAGE_DEFAULT;
            outDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(m_device->CreateTexture2D(&outDesc, nullptr, &m_vpOutTex)) || !m_vpOutTex) {
                m_vpFailed = true;
                return false;
            }

            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc{};
            outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            outViewDesc.Texture2D.MipSlice = 0;
            if (FAILED(m_videoDevice->CreateVideoProcessorOutputView(
                    m_vpOutTex, m_videoEnum, &outViewDesc, &m_vpOutView)) ||
                !m_vpOutView) {
                m_vpFailed = true;
                return false;
            }

            SDL_PropertiesID props = SDL_CreateProperties();
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_BGRA32);
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, dstW);
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, dstH);
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB);
            SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_D3D11_TEXTURE_POINTER, m_vpOutTex);
            m_vpOutSdlTex = SDL_CreateTextureWithProperties(m_renderer, props);
            SDL_DestroyProperties(props);
            if (!m_vpOutSdlTex) {
                m_vpFailed = true;
                return false;
            }

            m_vpSrcW = srcW;
            m_vpSrcH = srcH;
            m_vpDstW = dstW;
            m_vpDstH = dstH;
        }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc{};
        inViewDesc.FourCC = 0;
        inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inViewDesc.Texture2D.MipSlice = 0;
        inViewDesc.Texture2D.ArraySlice = sliceIdx;
        ID3D11VideoProcessorInputView* inView = nullptr;
        if (FAILED(m_videoDevice->CreateVideoProcessorInputView(
                decTex, m_videoEnum, &inViewDesc, &inView)) ||
            !inView) {
            return false;
        }

        const bool fullRange = (frame->color_range == AVCOL_RANGE_JPEG);
        const bool isBt601 = (frame->colorspace == AVCOL_SPC_BT470BG ||
                              frame->colorspace == AVCOL_SPC_SMPTE170M);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};
        inCs.Usage = 0;
        inCs.RGB_Range = 0;
        inCs.YCbCr_Matrix = isBt601 ? 0u : 1u;
        inCs.YCbCr_xvYCC = 0;
        inCs.Nominal_Range = fullRange ? 1u : 2u;
        m_videoContext->VideoProcessorSetStreamColorSpace(m_videoProcessor, 0, &inCs);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
        outCs.Usage = 0;
        outCs.RGB_Range = 0;
        outCs.YCbCr_Matrix = 1u;
        outCs.YCbCr_xvYCC = 0;
        outCs.Nominal_Range = 1u;
        m_videoContext->VideoProcessorSetOutputColorSpace(m_videoProcessor, &outCs);

        RECT srcRect{0, 0, srcW, srcH};
        RECT dstRect{0, 0, dstW, dstH};
        m_videoContext->VideoProcessorSetStreamFrameFormat(
            m_videoProcessor, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        m_videoContext->VideoProcessorSetStreamAutoProcessingMode(m_videoProcessor, 0, FALSE);
        m_videoContext->VideoProcessorSetStreamSourceRect(m_videoProcessor, 0, TRUE, &srcRect);
        m_videoContext->VideoProcessorSetStreamDestRect(m_videoProcessor, 0, TRUE, &dstRect);
        m_videoContext->VideoProcessorSetOutputTargetRect(m_videoProcessor, TRUE, &dstRect);

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = inView;
        const HRESULT hr = m_videoContext->VideoProcessorBlt(
            m_videoProcessor, m_vpOutView, 0, 1, &stream);
        inView->Release();
        if (FAILED(hr)) {
            m_vpFailed = true;
            return false;
        }
        return true;
    }

    bool ensureDirectNv12Output(int w, int h, SDL_Colorspace cs) {
        if (m_directNv12SdlTex && m_directNv12W == w && m_directNv12H == h && m_directNv12Cs == cs) {
            return true;
        }
        if (m_directNv12SdlTex) {
            SDL_DestroyTexture(m_directNv12SdlTex);
            m_directNv12SdlTex = nullptr;
        }
        if (m_directNv12Tex) {
            m_directNv12Tex->Release();
            m_directNv12Tex = nullptr;
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(w);
        desc.Height = static_cast<UINT>(h);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_directNv12Tex)) || !m_directNv12Tex) {
            return false;
        }

        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_NV12);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, w);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, h);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, cs);
        SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_D3D11_TEXTURE_POINTER, m_directNv12Tex);
        m_directNv12SdlTex = SDL_CreateTextureWithProperties(m_renderer, props);
        SDL_DestroyProperties(props);
        if (!m_directNv12SdlTex) {
            m_directNv12Tex->Release();
            m_directNv12Tex = nullptr;
            return false;
        }
        m_directNv12W = w;
        m_directNv12H = h;
        m_directNv12Cs = cs;
        return true;
    }

    bool ensureShaderOutput(int w, int h) {
        if (m_shaderOutSdlTex && m_shaderOutW == w && m_shaderOutH == h) {
            return true;
        }
        if (m_shaderOutSdlTex) {
            SDL_DestroyTexture(m_shaderOutSdlTex);
            m_shaderOutSdlTex = nullptr;
        }
        if (m_shaderOutRtv) {
            m_shaderOutRtv->Release();
            m_shaderOutRtv = nullptr;
        }
        if (m_shaderOutTex) {
            m_shaderOutTex->Release();
            m_shaderOutTex = nullptr;
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(w);
        desc.Height = static_cast<UINT>(h);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_shaderOutTex)) || !m_shaderOutTex) {
            return false;
        }

        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = desc.Format;
        rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(m_device->CreateRenderTargetView(m_shaderOutTex, &rtvDesc, &m_shaderOutRtv)) || !m_shaderOutRtv) {
            m_shaderOutTex->Release();
            m_shaderOutTex = nullptr;
            return false;
        }

        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_BGRA32);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_TARGET);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, w);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, h);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB);
        SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_D3D11_TEXTURE_POINTER, m_shaderOutTex);
        m_shaderOutSdlTex = SDL_CreateTextureWithProperties(m_renderer, props);
        SDL_DestroyProperties(props);
        if (!m_shaderOutSdlTex) {
            m_shaderOutRtv->Release();
            m_shaderOutRtv = nullptr;
            m_shaderOutTex->Release();
            m_shaderOutTex = nullptr;
            return false;
        }

        SDL_SetTextureScaleMode(m_shaderOutSdlTex, SDL_SCALEMODE_LINEAR);
        m_shaderOutW = w;
        m_shaderOutH = h;
        return true;
    }

    bool ensureHwCopyTexture(int w, int h, DXGI_FORMAT fmt) {
        if (m_hwCopyTex && m_hwCopyW == w && m_hwCopyH == h && m_hwCopyFmt == fmt) {
            return true;
        }
        if (m_hwCopySrvUv) { m_hwCopySrvUv->Release(); m_hwCopySrvUv = nullptr; }
        if (m_hwCopySrvY) { m_hwCopySrvY->Release(); m_hwCopySrvY = nullptr; }
        if (m_hwCopyTex) { m_hwCopyTex->Release(); m_hwCopyTex = nullptr; }

        if (fmt != DXGI_FORMAT_NV12 && fmt != DXGI_FORMAT_P010) {
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(w);
        desc.Height = static_cast<UINT>(h);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_hwCopyTex)) || !m_hwCopyTex) {
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Format = (fmt == DXGI_FORMAT_P010) ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        if (FAILED(m_device->CreateShaderResourceView(m_hwCopyTex, &srvDesc, &m_hwCopySrvY))) {
            return false;
        }

        srvDesc.Format = (fmt == DXGI_FORMAT_P010) ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(m_device->CreateShaderResourceView(m_hwCopyTex, &srvDesc, &m_hwCopySrvUv))) {
            return false;
        }

        m_hwCopyW = w;
        m_hwCopyH = h;
        m_hwCopyFmt = fmt;
        return true;
    }

    bool ensureDynamicBuffers(uint32_t totalBytes) {
        if (m_dynBuf[0] && m_dynBufSizeBytes >= totalBytes) {
            return true;
        }
        releaseDynBuffers();
        const uint32_t alignedBytes = (totalBytes + 15u) & ~15u;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = alignedBytes;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;

        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sd.BufferEx.FirstElement = 0;
        sd.BufferEx.NumElements = alignedBytes / 4u;
        sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;

        for (int i = 0; i < 2; ++i) {
            if (FAILED(m_device->CreateBuffer(&bd, nullptr, &m_dynBuf[i])) || !m_dynBuf[i]) {
                return false;
            }
            if (FAILED(m_device->CreateShaderResourceView(m_dynBuf[i], &sd, &m_dynBufSrv[i])) || !m_dynBufSrv[i]) {
                return false;
            }
        }
        m_dynBufSizeBytes = alignedBytes;
        return true;
    }

    static bool cpuHasAvx2() {
        static const bool supported = []() {
            int info[4]{};
            __cpuid(info, 0);
            if (info[0] < 7) return false;
            __cpuid(info, 1);
            const bool osxsave = (info[2] & (1 << 27)) != 0;
            const bool avx = (info[2] & (1 << 28)) != 0;
            if (!osxsave || !avx) return false;
            const unsigned long long xcr0 = _xgetbv(0);
            if ((xcr0 & 0x6ull) != 0x6ull) return false;
            __cpuidex(info, 7, 0);
            return (info[1] & (1 << 5)) != 0;
        }();
        return supported;
    }

    static void streamCopyBytes(uint8_t* d, const uint8_t* s, size_t n) {
        if (!cpuHasAvx2() || n < 256) {
            std::memcpy(d, s, n);
            return;
        }
        const size_t misalign = reinterpret_cast<uintptr_t>(d) & 31u;
        const size_t head = misalign ? (32u - misalign) : 0u;
        if (head > 0) {
            std::memcpy(d, s, head);
            d += head;
            s += head;
            n -= head;
        }
        while (n >= 128) {
            __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
            __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
            __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 64));
            __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 96));
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d), v0);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d + 32), v1);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d + 64), v2);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d + 96), v3);
            s += 128;
            d += 128;
            n -= 128;
        }
        while (n >= 32) {
            __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
            _mm256_stream_si256(reinterpret_cast<__m256i*>(d), v0);
            s += 32;
            d += 32;
            n -= 32;
        }
        if (n > 0) {
            std::memcpy(d, s, n);
        }
    }

    static void copyPlaneRowsTight(uint8_t* dst, uint32_t dstPitch,
                                   const uint8_t* src, int srcStride,
                                   int rowBytes, int rows) {
        if (rows <= 0 || rowBytes <= 0) return;
        if (static_cast<int>(dstPitch) == srcStride && srcStride >= rowBytes) {
            streamCopyBytes(dst, src, static_cast<size_t>(srcStride) * rows);
            return;
        }
        for (int y = 0; y < rows; ++y) {
            streamCopyBytes(dst + static_cast<size_t>(y) * dstPitch,
                            src + static_cast<size_t>(y) * srcStride,
                            static_cast<size_t>(rowBytes));
        }
    }

    void ensureUploadWorkerStarted() {
        if (m_uploadWorkerStarted) return;
        m_uploadWorkerQuit = false;
        m_uploadJobPending = false;
        m_uploadJobDone.store(true, std::memory_order_release);
        m_uploadWorker = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            for (;;) {
                UploadSubJob job;
                {
                    std::unique_lock<std::mutex> lk(m_uploadMtx);
                    m_uploadCv.wait(lk, [this]() {
                        return m_uploadJobPending || m_uploadWorkerQuit;
                    });
                    if (m_uploadWorkerQuit && !m_uploadJobPending) {
                        return;
                    }
                    job = m_uploadJob;
                    m_uploadJobPending = false;
                }
                auto w0 = std::chrono::steady_clock::now();
                if (job.yRows > 0) {
                    copyPlaneRowsTight(job.yDst, job.yDstPitch, job.ySrc,
                                       job.ySrcStride, job.yRowBytes, job.yRows);
                }
                if (job.cRows > 0) {
                    copyPlaneRowsTight(job.uDst, job.cDstPitch, job.uSrc,
                                       job.uSrcStride, job.cRowBytes, job.cRows);
                }
                if (job.hasV && job.cRows > 0) {
                    copyPlaneRowsTight(job.vDst, job.cDstPitch, job.vSrc,
                                       job.vSrcStride, job.cRowBytes, job.cRows);
                }
                if (cpuHasAvx2()) {
                    _mm_sfence();
                }
                m_profWorkerUs.fetch_add(
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - w0).count()),
                    std::memory_order_relaxed);
                m_uploadJobDone.store(true, std::memory_order_release);
            }
        });
        m_uploadWorkerStarted = true;
    }

    void stopUploadWorker() {
        if (!m_uploadWorkerStarted) return;
        {
            std::lock_guard<std::mutex> lk(m_uploadMtx);
            m_uploadWorkerQuit = true;
        }
        m_uploadCv.notify_all();
        if (m_uploadWorker.joinable()) {
            m_uploadWorker.join();
        }
        m_uploadWorkerStarted = false;
        m_uploadWorkerQuit = false;
        m_uploadJobPending = false;
        m_uploadJobDone.store(true, std::memory_order_release);
    }

    bool prepareShaderInput(const AVFrame* frame, ShaderInputBinding& out) {
        if (frame->format == AV_PIX_FMT_D3D11 && frame->data[0]) {
            if (m_dynBuf[0]) {
                releaseDynBuffers();
            }
            auto* decTex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
            const UINT sliceIdx = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
            D3D11_TEXTURE2D_DESC decDesc{};
            decTex->GetDesc(&decDesc);
            if (!ensureHwCopyTexture(static_cast<int>(decDesc.Width), static_cast<int>(decDesc.Height), decDesc.Format)) {
                return false;
            }
            m_context->CopySubresourceRegion(m_hwCopyTex, 0, 0, 0, 0, decTex, sliceIdx, nullptr);
            out.srv0 = m_hwCopySrvY;
            out.srv1 = m_hwCopySrvUv;
            out.srv2 = nullptr;
            out.bufSrv = nullptr;
            out.texW = m_hwCopyW;
            out.texH = m_hwCopyH;
            out.chromaW = (m_hwCopyW + 1) / 2;
            out.chromaH = (m_hwCopyH + 1) / 2;
            out.threePlane = false;
            out.tenBitUpper = (decDesc.Format == DXGI_FORMAT_P010);
            out.tenBitLower = false;
            out.useBufferMode = 0;
            return true;
        }
        if (m_hwCopyTex) {
            releaseHwCopyTextures();
        }

        const int w = frame->width;
        const int h = frame->height;
        const int cw = (w + 1) / 2;
        const int ch = (h + 1) / 2;

        const bool isPlanar3 =
            (frame->format == AV_PIX_FMT_YUV420P10LE ||
             frame->format == AV_PIX_FMT_YUV420P ||
             frame->format == AV_PIX_FMT_YUVJ420P);
        const bool isSemi2 =
            (frame->format == AV_PIX_FMT_P010LE ||
             frame->format == AV_PIX_FMT_NV12);
        if (!isPlanar3 && !isSemi2) {
            return false;
        }
        if (!frame->data[0] || !frame->data[1] || (isPlanar3 && !frame->data[2])) {
            return false;
        }

        const bool is16Bit = (frame->format == AV_PIX_FMT_YUV420P10LE ||
                              frame->format == AV_PIX_FMT_P010LE);
        const uint32_t bpc = is16Bit ? 2u : 1u;
        const uint32_t yRowBytes = static_cast<uint32_t>(w) * bpc;
        const bool yStrideDirect = (frame->linesize[0] >= static_cast<int>(yRowBytes)) &&
                                   ((frame->linesize[0] & 3) == 0);
        const uint32_t yPitch = yStrideDirect
            ? static_cast<uint32_t>(frame->linesize[0])
            : ((yRowBytes + 3u) & ~3u);
        const uint32_t cRowBytes = static_cast<uint32_t>(cw) * (isPlanar3 ? bpc : bpc * 2u);
        const bool cStrideDirect = (frame->linesize[1] >= static_cast<int>(cRowBytes)) &&
                                   ((frame->linesize[1] & 3) == 0) &&
                                   (!isPlanar3 || frame->linesize[1] == frame->linesize[2]);
        const uint32_t cPitch = cStrideDirect
            ? static_cast<uint32_t>(frame->linesize[1])
            : ((cRowBytes + 3u) & ~3u);

        const uint32_t yBytes = yPitch * static_cast<uint32_t>(h);
        const uint32_t cBytes = cPitch * static_cast<uint32_t>(ch);
        const uint32_t uOff = (yBytes + 3u) & ~3u;
        const uint32_t vOff = isPlanar3 ? ((uOff + cBytes + 3u) & ~3u) : 0u;
        const uint32_t totalBytes = isPlanar3 ? (vOff + cBytes) : (uOff + cBytes);

        if (!ensureDynamicBuffers(totalBytes)) {
            return false;
        }

        m_dynBufIndex = (m_dynBufIndex + 1) & 1;
        ID3D11Buffer* targetBuf = m_dynBuf[m_dynBufIndex];
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const auto t0 = std::chrono::steady_clock::now();
        if (FAILED(m_context->Map(targetBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return false;
        }
        const auto t1 = std::chrono::steady_clock::now();
        auto* baseDst = static_cast<uint8_t*>(mapped.pData);
        if (totalBytes >= (4u << 20) && h >= 64) {
            ensureUploadWorkerStarted();
            // Split ~52% main / ~48% worker so worker CV wakeup hides inside
            // main's slightly larger copy slice while both run ERMS memcpy.
            const int splitY = (h * 25) / 32;
            {
                std::lock_guard<std::mutex> lk(m_uploadMtx);
                m_uploadJob.yDst = baseDst + static_cast<size_t>(splitY) * yPitch;
                m_uploadJob.yDstPitch = yPitch;
                m_uploadJob.ySrc = frame->data[0] + static_cast<size_t>(splitY) * frame->linesize[0];
                m_uploadJob.ySrcStride = frame->linesize[0];
                m_uploadJob.yRowBytes = static_cast<int>(yRowBytes);
                m_uploadJob.yRows = h - splitY;
                m_uploadJob.uDst = baseDst + uOff;
                m_uploadJob.cDstPitch = cPitch;
                m_uploadJob.uSrc = frame->data[1];
                m_uploadJob.uSrcStride = frame->linesize[1];
                m_uploadJob.cRowBytes = static_cast<int>(cRowBytes);
                m_uploadJob.cRows = ch;
                m_uploadJob.hasV = isPlanar3;
                m_uploadJob.vDst = isPlanar3 ? (baseDst + vOff) : nullptr;
                m_uploadJob.vSrc = isPlanar3 ? frame->data[2] : nullptr;
                m_uploadJob.vSrcStride = isPlanar3 ? frame->linesize[2] : 0;
                m_uploadJobDone.store(false, std::memory_order_release);
                m_uploadJobPending = true;
            }
            m_uploadCv.notify_one();
            copyPlaneRowsTight(baseDst, yPitch, frame->data[0], frame->linesize[0],
                               static_cast<int>(yRowBytes), splitY);
            if (cpuHasAvx2()) {
                _mm_sfence();
            }
            const auto t2 = std::chrono::steady_clock::now();
            for (int spin = 0; !m_uploadJobDone.load(std::memory_order_acquire); ++spin) {
                if (spin < 1024) {
                    _mm_pause();
                } else {
                    SwitchToThread();
                }
            }
            const auto t3 = std::chrono::steady_clock::now();
            m_context->Unmap(targetBuf, 0);
            const auto t4 = std::chrono::steady_clock::now();
            m_profCount++;
            m_profMapUs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
            m_profCopyUs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count());
            m_profWaitUs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t3 - t2).count());
            m_profUnmapUs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t4 - t3).count());
        } else {
            copyPlaneRowsTight(baseDst, yPitch, frame->data[0], frame->linesize[0],
                               static_cast<int>(yRowBytes), h);
            copyPlaneRowsTight(baseDst + uOff, cPitch, frame->data[1], frame->linesize[1],
                               static_cast<int>(cRowBytes), ch);
            if (isPlanar3) {
                copyPlaneRowsTight(baseDst + vOff, cPitch, frame->data[2], frame->linesize[2],
                                   static_cast<int>(cRowBytes), ch);
            }
            if (cpuHasAvx2()) {
                _mm_sfence();
            }
            m_context->Unmap(targetBuf, 0);
        }

        out.srv0 = nullptr;
        out.srv1 = nullptr;
        out.srv2 = nullptr;
        out.bufSrv = m_dynBufSrv[m_dynBufIndex];
        out.texW = w;
        out.texH = h;
        out.chromaW = cw;
        out.chromaH = ch;
        out.threePlane = isPlanar3;
        out.tenBitUpper = (frame->format == AV_PIX_FMT_P010LE);
        out.tenBitLower = (frame->format == AV_PIX_FMT_YUV420P10LE);
        out.useBufferMode = isPlanar3 ? 1u : 2u;
        out.yRowPitchBytes = yPitch;
        out.uByteOffset = uOff;
        out.vByteOffset = vOff;
        out.cRowPitchBytes = cPitch;
        out.bytesPerComponent = bpc;
        return true;
    }

    static void fillShaderConstants(const AVFrame* frame,
                                    const D3D11RenderParams& params,
                                    const ShaderInputBinding& input,
                                    ShaderParams& cb) {
        const float w = static_cast<float>(frame->width);
        const float h = static_cast<float>(frame->height);
        const float cw = static_cast<float>((frame->width + 1) / 2);
        const float ch = static_cast<float>((frame->height + 1) / 2);

        cb.uvMaxX = w / static_cast<float>(std::max(1, input.texW));
        cb.uvMaxY = h / static_cast<float>(std::max(1, input.texH));
        cb.chromaMaxX = cw / static_cast<float>(std::max(1, input.chromaW));
        cb.chromaMaxY = ch / static_cast<float>(std::max(1, input.chromaH));

        cb.lumaTexelX = 1.0f / static_cast<float>(std::max(1, input.texW));
        cb.lumaTexelY = 1.0f / static_cast<float>(std::max(1, input.texH));
        cb.chromaTexelX = 1.0f / static_cast<float>(std::max(1, input.chromaW));
        cb.chromaTexelY = 1.0f / static_cast<float>(std::max(1, input.chromaH));

        cb.inputMode = input.threePlane ? 1.0f : 0.0f;
        cb.codeScale = input.tenBitLower ? (65535.0f / 1023.0f) : 1.0f;

        const bool fullRange = (frame->color_range == AVCOL_RANGE_JPEG ||
                                frame->format == AV_PIX_FMT_YUVJ420P);
        if (input.tenBitLower) {
            cb.yZero = fullRange ? 0.0f : (64.0f / 1023.0f);
            cb.yScale = fullRange ? 1.0f : (1023.0f / 876.0f);
            cb.uvCenter = 512.0f / 1023.0f;
            cb.uvScale = fullRange ? 1.0f : (1023.0f / 896.0f);
        } else if (input.tenBitUpper) {
            cb.yZero = fullRange ? 0.0f : ((64.0f * 64.0f) / 65535.0f);
            cb.yScale = fullRange ? 1.0f : (65535.0f / (876.0f * 64.0f));
            cb.uvCenter = (512.0f * 64.0f) / 65535.0f;
            cb.uvScale = fullRange ? 1.0f : (65535.0f / (896.0f * 64.0f));
        } else {
            cb.yZero = fullRange ? 0.0f : (16.0f / 255.0f);
            cb.yScale = fullRange ? 1.0f : (255.0f / 219.0f);
            cb.uvCenter = 128.0f / 255.0f;
            cb.uvScale = fullRange ? 1.0f : (255.0f / 224.0f);
        }

        // Color matrix standard
        if (frame->colorspace == AVCOL_SPC_BT2020_NCL ||
            frame->colorspace == AVCOL_SPC_BT2020_CL ||
            (params.hdrTransfer != HdrTransfer::None && frame->colorspace == AVCOL_SPC_UNSPECIFIED)) {
            cb.colorStd = 2.0f;  // BT.2020
        } else if (frame->colorspace == AVCOL_SPC_BT470BG ||
                   frame->colorspace == AVCOL_SPC_SMPTE170M) {
            cb.colorStd = 0.0f;  // BT.601
        } else if (frame->colorspace == AVCOL_SPC_BT709 ||
                   frame->width >= 1280 || frame->height >= 720) {
            cb.colorStd = 1.0f;  // BT.709
        } else {
            cb.colorStd = 0.0f;  // BT.601
        }

        if (params.hdrTransfer == HdrTransfer::PQ) {
            cb.hdrMode = 1.0f;
        } else if (params.hdrTransfer == HdrTransfer::HLG) {
            cb.hdrMode = 2.0f;
        } else {
            cb.hdrMode = 0.0f;
        }

        const float dstPeak = std::max(params.dstPeakNits, 10.0f);
        const float srcPeak = std::max(
            (params.srcPeakNits > 0.0f) ? params.srcPeakNits : kDefaultSourcePeakNits,
            dstPeak * 1.0001f);

        const double pqSrc = std::max(pqInverseEotf(srcPeak / 10000.0), 1e-6);
        const double maxLum = pqInverseEotf(dstPeak / 10000.0) / pqSrc;
        const double ks = std::min(1.5 * maxLum - 0.5, 0.9999);

        cb.pqSrcPeak = static_cast<float>(pqSrc);
        cb.maxLum = static_cast<float>(maxLum);
        cb.ks = static_cast<float>(ks);
        cb.dstPeakNits = dstPeak;

        cb.hlgSrcPeakNits = srcPeak;
        cb.hlgGammaMinusOne = static_cast<float>(hlgSystemGamma(srcPeak) - 1.0);

        const auto xf = makeEncodedColorTransform(params.colorAdjust);
        cb.colorAdjActive = xf.active ? 1.0f : 0.0f;
        cb.saturation = xf.saturation;
        cb.scaleR = xf.scale[0];
        cb.scaleG = xf.scale[1];
        cb.scaleB = xf.scale[2];
        cb.offsetR = xf.pedestal;
        cb.offsetG = xf.pedestal;
        cb.offsetB = xf.pedestal;
        cb._pad0 = 0.0f;
        cb._pad1 = 0.0f;

        cb.useBufferMode = input.useBufferMode;
        cb.yRowPitchBytes = input.yRowPitchBytes;
        cb.uByteOffset = input.uByteOffset;
        cb.vByteOffset = input.vByteOffset;
        cb.cRowPitchBytes = input.cRowPitchBytes;
        cb.srcWidth = static_cast<uint32_t>(frame->width);
        cb.srcHeight = static_cast<uint32_t>(frame->height);
        cb.bytesPerComponent = input.bytesPerComponent;
    }

    void saveD3D11State(SavedD3D11State& s) {
        m_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s.rtvs, &s.dsv);
        m_context->OMGetBlendState(&s.blendState, s.blendFactor, &s.sampleMask);
        m_context->RSGetState(&s.rasterState);
        s.numViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        m_context->RSGetViewports(&s.numViewports, s.viewports);
        m_context->IAGetInputLayout(&s.inputLayout);
        m_context->IAGetPrimitiveTopology(&s.topology);
        m_context->VSGetShader(&s.vs, nullptr, nullptr);
        m_context->PSGetShader(&s.ps, nullptr, nullptr);
        m_context->PSGetShaderResources(0, 5, s.psSrvs);
        m_context->PSGetSamplers(0, 1, s.psSamplers);
        m_context->PSGetConstantBuffers(0, 1, s.psCbs);
    }

    void restoreD3D11State(SavedD3D11State& s) {
        m_context->PSSetConstantBuffers(0, 1, s.psCbs);
        m_context->PSSetSamplers(0, 1, s.psSamplers);
        m_context->PSSetShaderResources(0, 5, s.psSrvs);
        m_context->PSSetShader(s.ps, nullptr, 0);
        m_context->VSSetShader(s.vs, nullptr, 0);
        m_context->IASetPrimitiveTopology(s.topology);
        m_context->IASetInputLayout(s.inputLayout);
        if (s.numViewports > 0) {
            m_context->RSSetViewports(s.numViewports, s.viewports);
        }
        m_context->RSSetState(s.rasterState);
        m_context->OMSetBlendState(s.blendState, s.blendFactor, s.sampleMask);
        m_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s.rtvs, s.dsv);

        for (auto*& rtv : s.rtvs) { if (rtv) { rtv->Release(); rtv = nullptr; } }
        if (s.dsv) { s.dsv->Release(); s.dsv = nullptr; }
        if (s.blendState) { s.blendState->Release(); s.blendState = nullptr; }
        if (s.rasterState) { s.rasterState->Release(); s.rasterState = nullptr; }
        if (s.inputLayout) { s.inputLayout->Release(); s.inputLayout = nullptr; }
        if (s.vs) { s.vs->Release(); s.vs = nullptr; }
        if (s.ps) { s.ps->Release(); s.ps = nullptr; }
        for (auto*& srv : s.psSrvs) { if (srv) { srv->Release(); srv = nullptr; } }
        if (s.psSamplers[0]) { s.psSamplers[0]->Release(); s.psSamplers[0] = nullptr; }
        if (s.psCbs[0]) { s.psCbs[0]->Release(); s.psCbs[0] = nullptr; }
    }
};

} // namespace video
} // namespace naikav

#endif // _WIN32
