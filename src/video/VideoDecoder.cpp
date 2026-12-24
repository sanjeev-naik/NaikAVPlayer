#include "video/VideoDecoder.hpp"
#include "core/FFmpegCompat.hpp"
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <libavutil/hwcontext_d3d11va.h>
#endif
#ifdef __linux__
#include <algorithm>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#endif

VideoDecoder::VideoDecoder(AVCodecParameters *codecParams, AVRational timeBase,
                           int64_t startTime,
                           ThreadSafeQueue<AVPacket *> &queue,
                           MetricRing<256> &decodeTimeRing,
                           MetricRing<256> &convertTimeRing,
                           std::atomic<bool> &profilingEnabled)
    : m_codecParams(codecParams), m_codecCtx(nullptr), m_swsCtx(nullptr),
      m_queue(queue), m_timeBase(timeBase), m_startTime(startTime),
      m_decodedFrame(nullptr), m_yuvFrame(nullptr), m_yuvBuffer(nullptr),
      m_yuvBufferSize(0), m_allocatedWidth(0), m_allocatedHeight(0),
      m_allocatedFormat(AV_PIX_FMT_NONE), m_allocatedTargetWidth(0),
      m_allocatedTargetHeight(0), m_currentFramePts(0.0),
      m_flushRequested(false), m_startTimeSaved(false), m_seeking(false),
      m_consecutiveEagainCount(0), m_hardwareRecoveryAttempts(0),
      m_decodeTimeRing(decodeTimeRing), m_convertTimeRing(convertTimeRing),
      m_profilingEnabled(profilingEnabled), m_hasDecodeStart(false) {}

static MetricRing<256> g_dummyDecodeRing;
static MetricRing<256> g_dummyConvertRing;
static std::atomic<bool> g_dummyVideoDecoderProfilingEnabled{false};

VideoDecoder::VideoDecoder(AVCodecParameters *codecParams, AVRational timeBase,
                           int64_t startTime,
                           ThreadSafeQueue<AVPacket *> &queue,
                           std::atomic<uint64_t> *decodeTimeTracker)
    : VideoDecoder(codecParams, timeBase, startTime, queue, g_dummyDecodeRing,
                   g_dummyConvertRing, g_dummyVideoDecoderProfilingEnabled) {
  (void)decodeTimeTracker;
}

VideoDecoder::~VideoDecoder() {
  releaseHdrContexts();
  releaseOutBufferPool();
  if (m_swsCtx) {
#if NAIKAV_HAVE_SWS_THREADED
    sws_free_context(&m_swsCtx);
#else
    sws_freeContext(m_swsCtx);
#endif
  }
  if (m_yuvBuffer) {
    av_free(m_yuvBuffer);
  }
  if (m_yuvFrame) {
    av_frame_free(&m_yuvFrame);
  }
  if (m_decodedFrame) {
    av_frame_free(&m_decodedFrame);
  }
  if (m_codecCtx) {
    avcodec_free_context(&m_codecCtx);
  }
  if (m_hwDeviceCtx) {
    av_buffer_unref(&m_hwDeviceCtx);
  }
}

bool g_disableHardwareDecoders = false;

// Pulls the mastering-display and content-light metadata off the stream
// header. These live in the container (or the codec extradata) and are
// therefore available whatever decoder is used, unlike the per-frame side
// data a hardware decoder may not produce.
// The per-frame time budget the adaptive scaler measures against. Taken
// from the stream's declared frame rate; a stream that declares none
// leaves the budget at 0, which disables adaptation rather than guessing.
void VideoDecoder::computeFrameBudget() {
  m_frameBudgetMs = 0.0;

  // The demuxer's figure first; AVCodecParameters::framerate is often
  // left unset, so it is only a fallback.
  double fps = m_sourceFrameRate;
#if NAIKAV_HAVE_CODECPAR_FRAMERATE
  if (fps <= 0.0 && m_codecParams) {
    const AVRational fr = m_codecParams->framerate;
    if (fr.num > 0 && fr.den > 0) {
      fps = av_q2d(fr);
    }
  }
#endif
  if (fps > 1.0 && fps < 1000.0) {
    m_frameBudgetMs = 1000.0 / fps;
    std::cout << "Video frame budget: " << m_frameBudgetMs << " ms (" << fps
              << " fps)" << std::endl;
  }
}

void VideoDecoder::readStreamHdrMetadata() {
  m_streamMasteringNits = 0.0f;
  m_streamContentLightNits = 0.0f;
  if (!m_codecParams) {
    return;
  }
#if NAIKAV_HAVE_CODECPAR_SIDE_DATA
  for (int i = 0; i < m_codecParams->nb_coded_side_data; ++i) {
    const AVPacketSideData &sd = m_codecParams->coded_side_data[i];
    if (!sd.data) {
      continue;
    }
    if (sd.type == AV_PKT_DATA_MASTERING_DISPLAY_METADATA &&
        sd.size >= sizeof(AVMasteringDisplayMetadata)) {
      const auto *meta =
          reinterpret_cast<const AVMasteringDisplayMetadata *>(sd.data);
      if (meta->has_luminance && meta->max_luminance.den != 0) {
        const double nits = av_q2d(meta->max_luminance);
        if (nits > 0.0) {
          m_streamMasteringNits = static_cast<float>(nits);
        }
      }
    } else if (sd.type == AV_PKT_DATA_CONTENT_LIGHT_LEVEL &&
               sd.size >= sizeof(AVContentLightMetadata)) {
      const auto *meta =
          reinterpret_cast<const AVContentLightMetadata *>(sd.data);
      if (meta->MaxCLL > 0) {
        m_streamContentLightNits = static_cast<float>(meta->MaxCLL);
      }
    }
  }
  if (m_streamMasteringNits > 0.0f || m_streamContentLightNits > 0.0f) {
    std::cout << "Stream HDR metadata: mastering peak " << m_streamMasteringNits
              << " nits, MaxCLL " << m_streamContentLightNits << " nits"
              << std::endl;
  }
#endif
}

namespace {
enum AVPixelFormat selectHwPixelFormat(AVCodecContext *ctx,
                                       const enum AVPixelFormat *pix_fmts) {
  auto *self = static_cast<VideoDecoder *>(ctx->opaque);
  if (self && self->hwPixFmtWanted() != AV_PIX_FMT_NONE) {
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
      if (*p == self->hwPixFmtWanted()) {
        self->setHwNegotiatedActive(true);
        return *p;
      }
    }
    self->setHwNegotiatedActive(false);
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
      const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(*p);
      if (!desc || !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
        return *p;
      }
    }
  }
  return pix_fmts[0];
}
} // namespace

bool VideoDecoder::initHardwareDeviceDecoder(AVCodecID codecId,
                                             AVCodecContext *&outCtx,
                                             const AVCodec *&outCodec) {
  // Prefer FFmpeg's built-in hwaccel-capable decoder over libdav1d for AV1
  // when probing hardware acceleration (libdav1d has no hwaccel configs).
  const AVCodec *hwCapableCodec = (codecId == AV_CODEC_ID_AV1)
                                      ? avcodec_find_decoder_by_name("av1")
                                      : avcodec_find_decoder(codecId);
  if (!hwCapableCodec) {
    return false;
  }

  const AVHWDeviceType hwTypes[] = {
#ifdef _WIN32
      AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_DXVA2,
#endif
#ifdef __linux__
      AV_HWDEVICE_TYPE_VAAPI,   AV_HWDEVICE_TYPE_DRM,
#endif
      AV_HWDEVICE_TYPE_NONE,
  };

  bool skipDxva2 = false;
  for (AVHWDeviceType type : hwTypes) {
    if (type == AV_HWDEVICE_TYPE_NONE) {
      continue;
    }
#ifdef _WIN32
    if (type == AV_HWDEVICE_TYPE_DXVA2 && skipDxva2) {
      continue;
    }
#endif
    AVPixelFormat wantedFmt = AV_PIX_FMT_NONE;
    for (int i = 0;; ++i) {
      const AVCodecHWConfig *cfg = avcodec_get_hw_config(hwCapableCodec, i);
      if (!cfg) {
        break;
      }
      if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
          cfg->device_type == type) {
        wantedFmt = cfg->pix_fmt;
        break;
      }
    }
    if (wantedFmt == AV_PIX_FMT_NONE) {
      continue;
    }

    AVBufferRef *hwDev = nullptr;
#ifdef _WIN32
    if (type == AV_HWDEVICE_TYPE_D3D11VA && m_externalD3d11Device) {
      hwDev = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
      if (hwDev) {
        auto *hwCtx = reinterpret_cast<AVHWDeviceContext *>(hwDev->data);
        auto *d3d11Ctx =
            hwCtx ? static_cast<AVD3D11VADeviceContext *>(hwCtx->hwctx)
                  : nullptr;
        if (d3d11Ctx) {
          auto *extDev = static_cast<ID3D11Device *>(m_externalD3d11Device);
          extDev->AddRef();
          d3d11Ctx->device = extDev;
          d3d11Ctx->lock = m_d3d11LockFn;
          d3d11Ctx->unlock = m_d3d11UnlockFn;
          d3d11Ctx->lock_ctx = m_d3d11LockCtx;
          // Leave BindFlags default (D3D11_BIND_DECODER) on decoder arrays:
          // D3D11VideoProcessor copies slices via CopySubresourceRegion to a
          // single-slice SRV texture, avoiding Intel D3D11VA + SRV driver
          // faults.
          d3d11Ctx->BindFlags = 0;
          if (av_hwdevice_ctx_init(hwDev) < 0) {
            av_buffer_unref(&hwDev);
          }
        } else {
          av_buffer_unref(&hwDev);
        }
      }
    }
#endif
#ifdef _WIN32
    if (!hwDev &&
        (av_hwdevice_ctx_create(&hwDev, type, nullptr, nullptr, 0) < 0 ||
         !hwDev)) {
      continue;
    }
#else
    if (av_hwdevice_ctx_create(&hwDev, type, nullptr, nullptr, 0) < 0 ||
        !hwDev) {
      continue;
    }
#endif

#ifdef _WIN32
    if (type == AV_HWDEVICE_TYPE_D3D11VA && m_codecParams) {
      auto *hwCtx = reinterpret_cast<AVHWDeviceContext *>(hwDev->data);
      auto *d3d11Ctx =
          hwCtx ? static_cast<AVD3D11VADeviceContext *>(hwCtx->hwctx) : nullptr;
      if (d3d11Ctx && d3d11Ctx->video_device) {
        static const GUID kH264VldNoFgt = {
            0x1b81be68,
            0xa0c7,
            0x11d3,
            {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
        static const GUID kHevcVldMain = {
            0x5b11d51b,
            0x2f4c,
            0x4452,
            {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
        static const GUID kHevcVldMain10 = {
            0x107af0e0,
            0xef1a,
            0x4d19,
            {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};
        static const GUID kVp9VldProfile0 = {
            0x463707f8,
            0xa1d0,
            0x4585,
            {0x87, 0x6d, 0x83, 0xaa, 0x6d, 0x60, 0xb8, 0x9e}};
        static const GUID kVp9VldProfile2 = {
            0xa4c749ef,
            0x6ecf,
            0x48aa,
            {0x84, 0x48, 0x50, 0xa7, 0xa1, 0x16, 0x5f, 0xf7}};
        static const GUID kAv1Profile0 = {
            0xb8be4ccb,
            0xcf53,
            0x46ba,
            {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};
        const AVPixFmtDescriptor *srcDesc = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(m_codecParams->format));
        const int bitDepth = (srcDesc && srcDesc->comp[0].depth > 0)
                                 ? srcDesc->comp[0].depth
                                 : (m_codecParams->bits_per_raw_sample > 8
                                        ? m_codecParams->bits_per_raw_sample
                                        : 8);
        const bool is10Bit = (bitDepth > 8);
        GUID requiredProfile{};
        bool checkProfile = true;
        if (codecId == AV_CODEC_ID_H264) {
          if (is10Bit) {
            // D3D11VA hardware decoders only support 8-bit H.264.
            av_buffer_unref(&hwDev);
            skipDxva2 = true;
            continue;
          }
          requiredProfile = kH264VldNoFgt;
        } else if (codecId == AV_CODEC_ID_HEVC) {
          requiredProfile = (is10Bit || m_codecParams->profile == 2)
                                ? kHevcVldMain10
                                : kHevcVldMain;
        } else if (codecId == AV_CODEC_ID_VP9) {
          requiredProfile = (is10Bit || m_codecParams->profile == 2)
                                ? kVp9VldProfile2
                                : kVp9VldProfile0;
        } else if (codecId == AV_CODEC_ID_AV1) {
          requiredProfile = kAv1Profile0;
        } else {
          checkProfile = false;
        }

        if (checkProfile) {
          // Cache D3D11 decoder profiles per ID3D11VideoDevice/ID3D11Device so
          // unsupported codecs (e.g. AV1 on Gen9.5) fail without
          // re-enumerating.
          static std::mutex s_profileCacheMutex;

          bool profileSupported = false;
          auto matchesRequired = [&requiredProfile](const GUID &prof) {
            return std::memcmp(&prof, &requiredProfile, sizeof(GUID)) == 0;
          };
          {
            static const ID3D11Device *s_cachedDevice = nullptr;
            static std::vector<GUID> s_cachedProfiles;
            std::lock_guard<std::mutex> cacheLock(s_profileCacheMutex);
            if (!m_externalD3d11Device ||
                s_cachedDevice !=
                    static_cast<const ID3D11Device *>(m_externalD3d11Device) ||
                s_cachedProfiles.empty()) {
              std::vector<GUID> probed;
              const UINT profileCount =
                  d3d11Ctx->video_device->GetVideoDecoderProfileCount();
              probed.reserve(profileCount);
              for (UINT p = 0; p < profileCount; ++p) {
                GUID prof{};
                if (SUCCEEDED(d3d11Ctx->video_device->GetVideoDecoderProfile(
                        p, &prof))) {
                  probed.push_back(prof);
                }
              }
              if (m_externalD3d11Device) {
                s_cachedDevice =
                    static_cast<const ID3D11Device *>(m_externalD3d11Device);
                s_cachedProfiles = std::move(probed);
                profileSupported =
                    std::any_of(s_cachedProfiles.begin(),
                                s_cachedProfiles.end(), matchesRequired);
              } else {
                profileSupported =
                    std::any_of(probed.begin(), probed.end(), matchesRequired);
              }
            } else {
              profileSupported =
                  std::any_of(s_cachedProfiles.begin(), s_cachedProfiles.end(),
                              matchesRequired);
            }
          }
          if (!profileSupported) {
            skipDxva2 = true;
            av_buffer_unref(&hwDev);
            continue;
          }
        }
      }
    }
#else
    (void)skipDxva2;
#endif
#ifdef __linux__
    if (type == AV_HWDEVICE_TYPE_VAAPI && m_codecParams) {
      auto linuxVaapiSupportsCodec = [this, codecId]() -> bool {
        // Stable libva public ABI values (verified via libva.so.2
        // vaProfileStr/vaEntrypointStr).
        constexpr int kVAEntrypointVLD = 1;
        constexpr int kVAProfileH264Main = 6;
        constexpr int kVAProfileH264High = 7;
        constexpr int kVAProfileH264ConstrainedBaseline = 13;
        constexpr int kVAProfileHEVCMain = 17;
        constexpr int kVAProfileHEVCMain10 = 18;
        constexpr int kVAProfileVP9Profile0 = 19;
        constexpr int kVAProfileVP9Profile2 = 21;
        constexpr int kVAProfileAV1Profile0 = 32;
        constexpr int kVAProfileAV1Profile1 = 33;
        constexpr int kVASurfaceAttribMaxWidth = 3;
        constexpr int kVASurfaceAttribMaxHeight = 5;

        struct VaProfileCaps {
          int profile = 0;
          int maxWidth = 0;
          int maxHeight = 0;
        };

        struct VaGenericValue {
          int type;
          union {
            int32_t i;
            // cppcheck-suppress unusedStructMember
            float f;
            // cppcheck-suppress unusedStructMember
            void *p;
          } value;
        };
        struct VaSurfaceAttrib {
          int type;
          uint32_t flags;
          VaGenericValue value;
        };
        static_assert(sizeof(VaSurfaceAttrib) == 24,
                      "VASurfaceAttrib ABI size mismatch");

        static std::mutex s_vaMutex;
        static std::vector<VaProfileCaps> s_vaVldProfiles;

        {
          std::lock_guard<std::mutex> lock(s_vaMutex);
          static bool s_vaProbed = false;
          static bool s_vaProbeValid = false;
          if (!s_vaProbed) {
            s_vaProbed = true;
            void *libVa = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
            void *libVaDrm = dlopen("libva-drm.so.2", RTLD_LAZY | RTLD_LOCAL);
            if (libVa && libVaDrm) {
              using GetDisplayDrmFn = void *(*)(int);
              using InitFn = int (*)(void *, int *, int *);
              using TermFn = int (*)(void *);
              using MaxProfFn = int (*)(void *);
              using QueryProfFn = int (*)(void *, int *, int *);
              using MaxEpFn = int (*)(void *);
              using QueryEpFn = int (*)(void *, int, int *, int *);
              using CreateCfgFn =
                  int (*)(void *, int, int, void *, int, uint32_t *);
              using DestroyCfgFn = int (*)(void *, uint32_t);
              using QuerySurfAttrFn =
                  int (*)(void *, uint32_t, VaSurfaceAttrib *, uint32_t *);

              GetDisplayDrmFn fnGetDisplayDRM = nullptr;
              InitFn fnInit = nullptr;
              TermFn fnTerm = nullptr;
              MaxProfFn fnMaxProf = nullptr;
              QueryProfFn fnQueryProf = nullptr;
              MaxEpFn fnMaxEp = nullptr;
              QueryEpFn fnQueryEp = nullptr;
              CreateCfgFn fnCreateCfg = nullptr;
              DestroyCfgFn fnDestroyCfg = nullptr;
              QuerySurfAttrFn fnQuerySurfAttr = nullptr;
              void *sym = nullptr;
              sym = dlsym(libVaDrm, "vaGetDisplayDRM");
              std::memcpy(&fnGetDisplayDRM, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaInitialize");
              std::memcpy(&fnInit, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaTerminate");
              std::memcpy(&fnTerm, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaMaxNumProfiles");
              std::memcpy(&fnMaxProf, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaQueryConfigProfiles");
              std::memcpy(&fnQueryProf, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaMaxNumEntrypoints");
              std::memcpy(&fnMaxEp, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaQueryConfigEntrypoints");
              std::memcpy(&fnQueryEp, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaCreateConfig");
              std::memcpy(&fnCreateCfg, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaDestroyConfig");
              std::memcpy(&fnDestroyCfg, &sym, sizeof(sym));
              sym = dlsym(libVa, "vaQuerySurfaceAttributes");
              std::memcpy(&fnQuerySurfAttr, &sym, sizeof(sym));

              if (fnGetDisplayDRM && fnInit && fnTerm && fnMaxProf &&
                  fnQueryProf && fnMaxEp && fnQueryEp) {
                int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
                if (fd >= 0) {
                  void *dpy = fnGetDisplayDRM(fd);
                  int maj = 0, min = 0;
                  if (dpy && fnInit(dpy, &maj, &min) == 0) {
                    const int maxP = fnMaxProf(dpy);
                    const int maxE = fnMaxEp(dpy);
                    if (maxP > 0 && maxE > 0) {
                      std::vector<int> profs(static_cast<size_t>(maxP), 0);
                      int numP = 0;
                      if (fnQueryProf(dpy, profs.data(), &numP) == 0 &&
                          numP > 0) {
                        std::vector<int> eps(static_cast<size_t>(maxE), 0);
                        for (int i = 0; i < numP; ++i) {
                          int numE = 0;
                          const int prof = profs[static_cast<size_t>(i)];
                          if (fnQueryEp(dpy, prof, eps.data(), &numE) == 0) {
                            for (int j = 0; j < numE; ++j) {
                              if (eps[static_cast<size_t>(j)] ==
                                  kVAEntrypointVLD) {
                                VaProfileCaps caps{};
                                caps.profile = prof;
                                if (fnCreateCfg && fnDestroyCfg &&
                                    fnQuerySurfAttr) {
                                  uint32_t cfg = 0;
                                  if (fnCreateCfg(dpy, prof, kVAEntrypointVLD,
                                                  nullptr, 0, &cfg) == 0) {
                                    uint32_t numAttrs = 0;
                                    fnQuerySurfAttr(dpy, cfg, nullptr,
                                                    &numAttrs);
                                    if (numAttrs > 0 && numAttrs < 128) {
                                      std::vector<VaSurfaceAttrib> attrs(
                                          numAttrs);
                                      if (fnQuerySurfAttr(dpy, cfg,
                                                          attrs.data(),
                                                          &numAttrs) == 0) {
                                        for (uint32_t a = 0; a < numAttrs;
                                             ++a) {
                                          if (attrs[a].type ==
                                              kVASurfaceAttribMaxWidth) {
                                            caps.maxWidth =
                                                attrs[a].value.value.i;
                                          } else if (
                                              attrs[a].type ==
                                              kVASurfaceAttribMaxHeight) {
                                            caps.maxHeight =
                                                attrs[a].value.value.i;
                                          }
                                        }
                                      }
                                    }
                                    fnDestroyCfg(dpy, cfg);
                                  }
                                }
                                s_vaVldProfiles.push_back(caps);
                                break;
                              }
                            }
                          }
                        }
                        s_vaProbeValid = true;
                      }
                    }
                    fnTerm(dpy);
                  }
                  close(fd);
                }
              }
            }
          }
          if (!s_vaProbeValid) {
            return true; // Fail open if libva/renderD128 probe could not
                         // complete.
          }
        }

        const AVPixFmtDescriptor *srcDesc = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(m_codecParams->format));
        const int bitDepth = (srcDesc && srcDesc->comp[0].depth > 0)
                                 ? srcDesc->comp[0].depth
                                 : (m_codecParams->bits_per_raw_sample > 8
                                        ? m_codecParams->bits_per_raw_sample
                                        : 8);
        const bool is10Bit = (bitDepth > 8);
        const int vidW = m_codecParams->width;
        const int vidH = m_codecParams->height;
        auto has = [&](int p) {
          for (const auto &c : s_vaVldProfiles) {
            if (c.profile != p) {
              continue;
            }
            if ((c.maxWidth > 0 && vidW > c.maxWidth) ||
                (c.maxHeight > 0 && vidH > c.maxHeight)) {
              return false;
            }
            return true;
          }
          return false;
        };

        if (codecId == AV_CODEC_ID_H264) {
          if (is10Bit) {
            return false;
          }
          return has(kVAProfileH264High) || has(kVAProfileH264Main) ||
                 has(kVAProfileH264ConstrainedBaseline);
        } else if (codecId == AV_CODEC_ID_HEVC) {
          return (is10Bit || m_codecParams->profile == 2)
                     ? has(kVAProfileHEVCMain10)
                     : has(kVAProfileHEVCMain);
        } else if (codecId == AV_CODEC_ID_VP9) {
          return (is10Bit || m_codecParams->profile == 2)
                     ? has(kVAProfileVP9Profile2)
                     : has(kVAProfileVP9Profile0);
        } else if (codecId == AV_CODEC_ID_AV1) {
          return has(kVAProfileAV1Profile0) || has(kVAProfileAV1Profile1);
        }
        return true;
      };

      if (!linuxVaapiSupportsCodec()) {
        std::cout
            << "VA-API device does not advertise decode profile for codec "
            << avcodec_get_name(codecId) << "; skipping VA-API." << '\n';
        av_buffer_unref(&hwDev);
        continue;
      }
    }
#endif

    AVCodecContext *ctx = avcodec_alloc_context3(hwCapableCodec);
    if (!ctx) {
      av_buffer_unref(&hwDev);
      continue;
    }
    if (avcodec_parameters_to_context(ctx, m_codecParams) < 0) {
      avcodec_free_context(&ctx);
      av_buffer_unref(&hwDev);
      continue;
    }

    m_hwDeviceType = type;
    m_hwPixFmtWanted = wantedFmt;
    m_hwNegotiatedActive = true;
    ctx->thread_count = 1;
    ctx->thread_type = 0;
    ctx->pkt_timebase = m_timeBase;
    ctx->hw_device_ctx = av_buffer_ref(hwDev);
    ctx->opaque = this;
    ctx->get_format = selectHwPixelFormat;

    if (avcodec_open2(ctx, hwCapableCodec, nullptr) == 0) {
      m_hwDeviceCtx = hwDev;
      outCtx = ctx;
      outCodec = hwCapableCodec;
      const char *typeName = av_hwdevice_get_type_name(type);
      std::cout << "Using decoder: " << hwCapableCodec->name << " ("
                << (typeName ? typeName : "hw") << ")" << '\n';
      return true;
    }

    avcodec_free_context(&ctx);
    av_buffer_unref(&hwDev);
    m_hwDeviceType = AV_HWDEVICE_TYPE_NONE;
    m_hwPixFmtWanted = AV_PIX_FMT_NONE;
    m_hwNegotiatedActive = false;
  }
  return false;
}

bool VideoDecoder::init() {
  resetLastFrameColorInfo();
  readStreamHdrMetadata();
  computeFrameBudget();
  AVCodecContext *codecCtx = nullptr;
  const AVCodec *codec = nullptr;

  m_hwDeviceType = AV_HWDEVICE_TYPE_NONE;
  m_hwPixFmtWanted = AV_PIX_FMT_NONE;
  m_hwNegotiatedActive = false;
  if (m_hwDeviceCtx) {
    av_buffer_unref(&m_hwDeviceCtx);
  }

  const char **candidates = nullptr;
  size_t numCandidates = 0;

  const char *h264Candidates[] = {
#ifdef _WIN32
      "h264_qsv", "h264_cuvid", "h264_amf",
#endif
#ifdef __linux__
      "h264_qsv", "h264_cuvid", "h264_v4l2m2m",
#endif
  };

  const char *hevcCandidates[] = {
#ifdef _WIN32
      "hevc_qsv",     "hevc_cuvid", "hevc_amf",
#endif
#ifdef __linux__
      "hevc_v4l2m2m", "hevc_qsv",   "hevc_cuvid",
#endif
  };

  const char *vp9Candidates[] = {
#ifdef _WIN32
      "vp9_qsv", "vp9_cuvid", "vp9_amf",
#endif
#ifdef __linux__
      "vp9_qsv", "vp9_cuvid",
#endif
  };

  const char *av1Candidates[] = {
#ifdef _WIN32
      "av1_qsv", "av1_cuvid", "av1_amf",
#endif
#ifdef __linux__
      "av1_qsv", "av1_cuvid",
#endif
  };

  if (!g_disableHardwareDecoders && m_codecParams) {
    const AVCodecID cid = m_codecParams->codec_id;
    const bool eligibleCodec =
        (cid == AV_CODEC_ID_H264 || cid == AV_CODEC_ID_HEVC ||
         cid == AV_CODEC_ID_VP9 || cid == AV_CODEC_ID_AV1);

#ifndef _WIN32
    if (eligibleCodec) {
      // On Linux/Raspberry Pi, try native AVHWDeviceContext backends
      // (VAAPI/DRM) first for zero/low-copy DMA-BUF and HDR SEI retention.
      initHardwareDeviceDecoder(cid, codecCtx, codec);
    }
#else
    if (eligibleCodec && m_externalD3d11Device) {
      // With a shared SDL D3D11 device, prefer D3D11VA first so decoded
      // surfaces stay GPU-resident in VRAM for zero-copy rendering and HLSL
      // tone mapping.
      initHardwareDeviceDecoder(cid, codecCtx, codec);
    }
#endif

    // When D3D11VA already inspected the shared GPU's supported decode profiles
    // and rejected AV1 (e.g. Intel Gen9.5 Iris Plus 655), skip redundant
    // av1_qsv/cuvid/amf driver initialization probes that add ~450 ms startup
    // latency.
    bool skipVendorCandidates = false;
#ifdef _WIN32
    if (!codecCtx && cid == AV_CODEC_ID_AV1 && m_externalD3d11Device) {
      static std::mutex s_vendorMutex;
      static ID3D11Device *s_vendorDev = nullptr;
      static UINT s_vendorId = 0;
      std::lock_guard<std::mutex> vlk(s_vendorMutex);
      if (s_vendorDev != static_cast<ID3D11Device *>(m_externalD3d11Device)) {
        s_vendorDev = static_cast<ID3D11Device *>(m_externalD3d11Device);
        s_vendorId = 0;
        IDXGIDevice *dxgiDev = nullptr;
        if (SUCCEEDED(s_vendorDev->QueryInterface(
                __uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgiDev))) &&
            dxgiDev) {
          IDXGIAdapter *adapter = nullptr;
          if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
              s_vendorId = desc.VendorId;
            }
            adapter->Release();
          }
          dxgiDev->Release();
        }
      }
      if (s_vendorId == 0x8086) { // Intel iGPU shares D3D11VA & QSV decode ASIC
        skipVendorCandidates = true;
      }
    }
#endif

    // cppcheck-suppress knownConditionTrueFalse
    if (!codecCtx && !skipVendorCandidates) {
      if (cid == AV_CODEC_ID_H264) {
        candidates = h264Candidates;
        numCandidates = sizeof(h264Candidates) / sizeof(h264Candidates[0]);
      } else if (cid == AV_CODEC_ID_HEVC) {
        candidates = hevcCandidates;
        numCandidates = sizeof(hevcCandidates) / sizeof(hevcCandidates[0]);
      } else if (cid == AV_CODEC_ID_VP9) {
        candidates = vp9Candidates;
        numCandidates = sizeof(vp9Candidates) / sizeof(vp9Candidates[0]);
      } else if (cid == AV_CODEC_ID_AV1) {
        candidates = av1Candidates;
        numCandidates = sizeof(av1Candidates) / sizeof(av1Candidates[0]);
      }
    }

    if (candidates && numCandidates > 0) {
#ifdef __linux__
      bool linuxQsvDeviceChecked = false;
      bool linuxQsvDeviceAvailable = false;
#endif
      for (size_t i = 0; i < numCandidates; ++i) {
        const char *name = candidates[i];
#ifdef __linux__
        const bool isQsvCandidate = (std::strstr(name, "_qsv") != nullptr);
        if (isQsvCandidate) {
          if (!linuxQsvDeviceChecked) {
            linuxQsvDeviceChecked = true;
            AVBufferRef *qsvTest = nullptr;
            if (av_hwdevice_ctx_create(&qsvTest, AV_HWDEVICE_TYPE_QSV, nullptr,
                                       nullptr, 0) >= 0 &&
                qsvTest) {
              linuxQsvDeviceAvailable = true;
              av_buffer_unref(&qsvTest);
            }
          }
          if (!linuxQsvDeviceAvailable) {
            std::cerr << "Hardware decoder " << name
                      << " unavailable (no QSV device), trying next..."
                      << std::endl;
            continue;
          }
        }
#endif
        const AVCodec *candidate = avcodec_find_decoder_by_name(name);
        if (!candidate)
          continue;

        AVCodecContext *ctx = avcodec_alloc_context3(candidate);
        if (!ctx)
          continue;

        if (avcodec_parameters_to_context(ctx, m_codecParams) < 0) {
          avcodec_free_context(&ctx);
          continue;
        }

        ctx->thread_count = 1;
        ctx->thread_type = 0;
        ctx->pkt_timebase = m_timeBase;

        // Try opening this decoder.
        if (avcodec_open2(ctx, candidate, nullptr) == 0) {
          std::string candName(name);
          bool isV4L2 = (candName.find("v4l2m2m") != std::string::npos);

          bool probeOk = true;
          // DRY-RUN CHECK: Validate hardware session initialization for
          // non-v4l2 decoders. For v4l2m2m (e.g. Raspberry Pi), sending raw
          // extradata packets can cause kernel ioctl(VIDIOC_DQBUF) to block in
          // uninterruptible sleep (D-state).
          if (!isV4L2) {
            AVPacket *testPkt = av_packet_alloc();
            if (m_codecParams->extradata && m_codecParams->extradata_size > 0) {
              testPkt->data = m_codecParams->extradata;
              testPkt->size = m_codecParams->extradata_size;
            }
            int sendRet = avcodec_send_packet(ctx, testPkt);
            testPkt->data = nullptr;
            testPkt->size = 0;
            av_packet_free(&testPkt);

            int receiveRet = AVERROR(EAGAIN);
            if (sendRet >= 0 || sendRet == AVERROR(EAGAIN) ||
                sendRet == AVERROR_INVALIDDATA) {
              AVFrame *tempFrame = av_frame_alloc();
              if (tempFrame) {
                receiveRet = avcodec_receive_frame(ctx, tempFrame);
                av_frame_free(&tempFrame);
              }
            }

            bool sendOk =
                (sendRet >= 0 || sendRet == AVERROR(EAGAIN) ||
                 sendRet == AVERROR_EOF || sendRet == AVERROR_INVALIDDATA);
            bool receiveOk =
                (receiveRet >= 0 || receiveRet == AVERROR(EAGAIN) ||
                 receiveRet == AVERROR_EOF);
            probeOk = sendOk && receiveOk;
          }

          if (probeOk) {
            codec = candidate;
            codecCtx = ctx;
            avcodec_flush_buffers(codecCtx); // reset internal state after probe
            std::cout << "Using decoder: " << codec->name << '\n';
            break;
          }
        }

        std::cerr << "Hardware decoder " << candidate->name
                  << " unavailable, trying next..." << std::endl;

        avcodec_free_context(&ctx);
      }
    }

#ifdef _WIN32
    // On Windows, fall back to D3D11VA/DXVA2 when vendor-specific decoders
    // (QSV/CUVID/AMF) are unavailable or do not support the bitstream/profile
    // (for example, VP9 or non-Intel/non-NVIDIA GPUs). QSV/CUVID/AMF are tried
    // first because D3D11VA's av_hwframe_transfer_data GPU->CPU readback adds
    // ~25-32 ms/frame on 4K P010 streams compared to QSV surface download.
    if (!codecCtx && eligibleCodec) {
      initHardwareDeviceDecoder(cid, codecCtx, codec);
    }
#endif
  }

  // Fall back to software decoder.
  if (!codecCtx) {
    codec = avcodec_find_decoder(m_codecParams->codec_id);
    if (!codec) {
      std::cerr << "Error: No decoder found." << std::endl;
      return false;
    }

    codecCtx = avcodec_alloc_context3(codec);
    if (!codecCtx) {
      std::cerr << "Error: Failed to allocate codec context." << std::endl;
      return false;
    }

    if (avcodec_parameters_to_context(codecCtx, m_codecParams) < 0) {
      avcodec_free_context(&codecCtx);
      std::cerr << "Error: Failed to copy codec parameters." << std::endl;
      return false;
    }

    // Set threads count and timebase for decoding acceleration
    codecCtx->thread_count =
        m_requestedThreadCount; // 0 = FFmpeg decides automatically based on
                                // core count
    codecCtx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    codecCtx->pkt_timebase = m_timeBase;

    AVDictionary *codecOpts = nullptr;
    if (m_dav1dMaxFrameDelay >= 0 && codec->name &&
        std::strcmp(codec->name, "libdav1d") == 0) {
      av_dict_set(&codecOpts, "max_frame_delay",
                  std::to_string(m_dav1dMaxFrameDelay).c_str(), 0);
    }

    if (avcodec_open2(codecCtx, codec, codecOpts ? &codecOpts : nullptr) < 0) {
      av_dict_free(&codecOpts);
      avcodec_free_context(&codecCtx);
      std::cerr << "Error: Failed to open software decoder." << std::endl;
      return false;
    }
    av_dict_free(&codecOpts);

    std::cout << "Using decoder: " << codec->name
              << " (software, threads=" << codecCtx->thread_count << ")"
              << std::endl;
  }

  m_codecCtx = codecCtx;

  m_decodedFrame = av_frame_alloc();
  m_yuvFrame = av_frame_alloc();
  if (!m_decodedFrame || !m_yuvFrame) {
    std::cerr << "Error: Could not allocate video frames" << std::endl;
    return false;
  }

  // Allocate YUV buffer space matching the video dimensions (defer unused 12.4
  // MB buffer on 4K+ streams that render via GPU zero-copy/shader or pooled
  // AVFrames).
  m_yuvBufferSize = av_image_get_buffer_size(
      AV_PIX_FMT_YUV420P, m_codecCtx->width, m_codecCtx->height, 1);

  if (m_codecCtx->width < 2560 && m_codecCtx->height < 1440) {
    m_yuvBuffer = static_cast<uint8_t *>(av_malloc(m_yuvBufferSize));
    if (!m_yuvBuffer) {
      std::cerr << "Error: Could not allocate memory for YUV buffer"
                << std::endl;
      return false;
    }

    // Bind buffer segments to YUV frame planes (Y, U, V)
    int ret = av_image_fill_arrays(m_yuvFrame->data, m_yuvFrame->linesize,
                                   m_yuvBuffer, AV_PIX_FMT_YUV420P,
                                   m_codecCtx->width, m_codecCtx->height, 1);

    if (ret < 0) {
      std::cerr << "Error: Could not associate YUV buffer to frame data planes"
                << std::endl;
      return false;
    }
  }

  m_allocatedWidth = m_codecCtx->width;
  m_allocatedHeight = m_codecCtx->height;
  m_allocatedFormat = m_codecCtx->pix_fmt;
  m_allocatedTargetWidth = m_codecCtx->width;
  m_allocatedTargetHeight = m_codecCtx->height;

  std::cout << "Video initialized successfully. Resolution: "
            << m_codecCtx->width << "x" << m_codecCtx->height << std::endl;
  return true;
}

void VideoDecoder::flush() {
  m_flushRequested = true;
  m_currentFramePts.store(0.0, std::memory_order_relaxed);
  m_seeking = true;
  m_hasDecodeStart = false;
  // The pipeline no longer holds a converted frame, so the HUD's "tone
  // mapping active" line would otherwise keep describing the frame from
  // before the seek until a new one is converted. Cleared rather than
  // left stale so a seek into an SDR segment (or one that lands on a
  // frame the mapper rejects) does not read as still tone mapping.
  m_lastFrameToneMapped = false;
  // The frame after a seek has no relationship to the one before it, so
  // the smoothed dynamic peak must not carry across the jump.
  m_dynamicPeak.reset();
  m_lastFrameDynamicPeak = 0.0f;
  // A seek is followed by a catch-up burst whose timings say nothing
  // about steady-state playback, so the scale starts over.
  m_adaptiveScale.reset();
  if (m_codecCtx) {
    m_codecCtx->skip_frame = AVDISCARD_DEFAULT;
  }
  resetLastFrameColorInfo();
}

void VideoDecoder::resetLastFrameColorInfo() {
  m_hasLastFrameColorInfo = false;
  m_lastFrameColorspace = AVCOL_SPC_UNSPECIFIED;
  m_lastFrameColorPrimaries = AVCOL_PRI_UNSPECIFIED;
  m_lastFrameColorTrc = AVCOL_TRC_UNSPECIFIED;
  m_lastFrameColorRange = AVCOL_RANGE_UNSPECIFIED;
  m_lastFramePixelFormat = AV_PIX_FMT_NONE;
  m_lastFrameHasMasteringMetadata = false;
  m_lastFrameHasHdrPlus = false;
  m_lastFrameHasDovi = false;
}

void VideoDecoder::captureFrameColorMetadata(const AVFrame *frame) {
  if (!frame || frame->width <= 0) {
    return;
  }
  m_hasLastFrameColorInfo = true;
  m_lastFrameColorspace = frame->colorspace;
  m_lastFrameColorPrimaries = frame->color_primaries;
  m_lastFrameColorTrc = frame->color_trc;
  m_lastFrameColorRange = frame->color_range;
  m_lastFramePixelFormat = static_cast<AVPixelFormat>(frame->format);
  m_lastFrameHasMasteringMetadata = false;
  m_lastFrameHasHdrPlus = false;
  m_lastFrameHasDovi = false;
  for (int i = 0; i < frame->nb_side_data; ++i) {
    const AVFrameSideData *sd = frame->side_data[i];
    if (!sd) {
      continue;
    }
#if NAIKAV_HAVE_HDR10PLUS
    if (sd->type == AV_FRAME_DATA_DYNAMIC_HDR_PLUS) {
      m_lastFrameHasHdrPlus = true;
    } else
#endif
#if NAIKAV_HAVE_DOVI_METADATA
        if (sd->type == AV_FRAME_DATA_DOVI_METADATA) {
      m_lastFrameHasDovi = true;
    } else
#endif
        if (sd->type == AV_FRAME_DATA_MASTERING_DISPLAY_METADATA) {
      m_lastFrameHasMasteringMetadata = true;
    }
  }
}

bool VideoDecoder::decodeNextFrame() {
  if (!m_codecCtx) {
    m_hasDecodeStart = false;
    return false;
  }
  if (m_flushRequested) {
    if (m_decodedFrame) {
      if (isHardware()) {
        // Drain hardware decoders before flushing to release surface
        // references. Only AVERROR_EOF means draining is actually finished:
        // async hardware wrappers (e.g. QSV) can return EAGAIN transiently
        // while a decode is still in flight, and treating that as "done" leaves
        // a buffered frame from before the seek to leak through later, landing
        // a catch-up on the wrong target. Retry EAGAIN briefly; give up on a
        // real error so a genuinely broken decoder can't hang the seek.
        avcodec_send_packet(m_codecCtx, nullptr);
        int drainRet;
        int drainEagainRetries = 0;
        while ((drainRet = avcodec_receive_frame(m_codecCtx, m_decodedFrame)) !=
               AVERROR_EOF) {
          if (drainRet >= 0) {
            av_frame_unref(m_decodedFrame);
            drainEagainRetries = 0;
            continue;
          }
          if (drainRet == AVERROR(EAGAIN) && drainEagainRetries < 50) {
            drainEagainRetries++;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
          }
          break; // real error, or drain never completed -- stop waiting
        }
      }
      // Software decoders (including libdav1d) hold no external HW surface
      // pool, so flushing buffers directly avoids synchronously draining
      // ~8-16 buffered 4K lookahead frames on every seek.
      avcodec_flush_buffers(m_codecCtx);
    }
    m_flushRequested = false;
    m_currentFramePts.store(0.0, std::memory_order_relaxed);
    // A freshly flushed decoder legitimately needs several packets before it
    // produces a frame again; don't let that look like a stuck hardware
    // decoder and trigger a needless software fallback after a seek.
    m_consecutiveEagainCount = 0;
  }

  AVPacket *packet = nullptr;
  while (true) {
    // 1. Attempt to receive a decoded frame from the codec's internal buffers
    const auto recvStart = m_profilingEnabled.load(std::memory_order_relaxed)
                               ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
    int ret = avcodec_receive_frame(m_codecCtx, m_decodedFrame);
    if (ret >= 0) {
      m_consecutiveEagainCount = 0;
      m_hardwareRecoveryAttempts =
          0; // a real frame proves the session is healthy
      // We have successfully decoded a frame.
      if (m_profilingEnabled.load(std::memory_order_relaxed)) {
        const auto end = std::chrono::steady_clock::now();
        const auto origin = m_hasDecodeStart ? m_decodeStart : recvStart;
        float us = static_cast<float>(
            std::chrono::duration_cast<std::chrono::microseconds>(end - origin)
                .count());
        m_lastDecodeUs = us;
        m_decodeTimeRing.record(us);
        m_hasDecodeStart = false;
      } else {
        m_hasDecodeStart = false;
      }
      // Compute the Presentation Timestamp (PTS) in seconds relative to the
      // start of the stream
      if (m_decodedFrame->pts != AV_NOPTS_VALUE) {
        m_currentFramePts.store((m_decodedFrame->pts - m_startTime) *
                                    av_q2d(m_timeBase),
                                std::memory_order_relaxed);
      } else if (m_decodedFrame->pkt_dts != AV_NOPTS_VALUE) {
        m_currentFramePts.store((m_decodedFrame->pkt_dts - m_startTime) *
                                    av_q2d(m_timeBase),
                                std::memory_order_relaxed);
      }
      captureFrameColorMetadata(m_decodedFrame);
      return true;
    }

    if (ret == AVERROR_EOF) {
      m_hasDecodeStart = false;
      return false;
    }

    // If the decoder needs more packet data (EAGAIN), fetch next packet from
    // the queue
    if (ret == AVERROR(EAGAIN)) {
      if (!packet) {
        if (!m_queue.try_pop(packet)) {
          m_hasDecodeStart = false;
          return false; // Queue empty/aborted, do not block main thread!
        }

        if (m_seekGeneration) {
          const uint64_t currentGeneration =
              m_seekGeneration->load(std::memory_order_relaxed);
          const uint64_t packetGeneration =
              naikavPacketGeneration(packet, currentGeneration);
          if (packetGeneration != currentGeneration) {
            // This packet's data was read from before the most recent seek
            // (tagged by the demuxer at read time -- see Demuxer.hpp's
            // m_seekGeneration comment). Drop it here, before it ever
            // reaches the codec, instead of letting a stale frame come out
            // the other end. Loop back around to try the next packet.
            av_packet_free(&packet);
            packet = nullptr;
            continue;
          }
        }

        // Only count EAGAINs where we actually feed the decoder a packet.
        // An empty packet queue (startup, EOF, seek) is not a stuck decoder.
        m_consecutiveEagainCount++;
        if (m_consecutiveEagainCount > 64 && isHardware()) {
          std::cerr
              << "Hardware decoder " << m_codecCtx->codec->name
              << " stuck (no frames decoded after 64 packets). Recovering..."
              << std::endl;
          if (!recoverHardwareDecoder()) {
            av_packet_free(&packet);
            m_hasDecodeStart = false;
            return false;
          }
        }
      }

      const bool prof = m_profilingEnabled.load(std::memory_order_relaxed);
      if (!m_hasDecodeStart && prof) {
        m_decodeStart = std::chrono::steady_clock::now();
        m_hasDecodeStart = true;
      }
      const auto sendStart = prof ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
      ret = avcodec_send_packet(m_codecCtx, packet);
      if (prof && m_decodeSubmitRing) {
        const float sendUs = static_cast<float>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - sendStart)
                .count());
        m_lastDecodeSubmitUs = sendUs;
        m_decodeSubmitRing->record(sendUs);
      }
      if (ret == AVERROR(EAGAIN)) {
        continue;
      }
      if (ret < 0 && ret != AVERROR_INVALIDDATA && isHardware()) {
        std::cerr << "Hardware decoder " << m_codecCtx->codec->name
                  << " failed on send. Recovering..." << std::endl;
        if (recoverHardwareDecoder()) {
          ret = avcodec_send_packet(m_codecCtx, packet);
        }
      }
      av_packet_free(&packet); // Release packet wrapper
      packet = nullptr;
      if (ret == AVERROR_INVALIDDATA) {
        continue;
      }
      if (ret < 0) {
        m_hasDecodeStart = false;
        return false; // Critical send error
      }
    } else {
      // Unhandled decoding error
      if (isHardware()) {
        std::cerr << "Hardware decoder " << m_codecCtx->codec->name
                  << " failed on receive (" << ret << "). Recovering..."
                  << std::endl;
        if (recoverHardwareDecoder()) {
          continue; // retry receive/send (including any pending packet) on the
                    // new context
        }
      }
      if (packet) {
        av_packet_free(&packet);
      }
      m_hasDecodeStart = false;
      return false;
    }
  }
}

naikav::video::HdrTransfer VideoDecoder::hdrTransferOf(const AVFrame *frame) {
  if (!frame) {
    return naikav::video::HdrTransfer::None;
  }
  switch (frame->color_trc) {
  case AVCOL_TRC_SMPTE2084:
    return naikav::video::HdrTransfer::PQ;
  case AVCOL_TRC_ARIB_STD_B67:
    return naikav::video::HdrTransfer::HLG;
  default:
    return naikav::video::HdrTransfer::None;
  }
}

float VideoDecoder::masteringPeakNits(const AVFrame *frame) {
  if (!frame) {
    return 0.0f;
  }
  for (int i = 0; i < frame->nb_side_data; ++i) {
    const AVFrameSideData *sd = frame->side_data[i];
    if (!sd || sd->type != AV_FRAME_DATA_MASTERING_DISPLAY_METADATA ||
        !sd->data) {
      continue;
    }
    const auto *meta =
        reinterpret_cast<const AVMasteringDisplayMetadata *>(sd->data);
    // has_luminance guards against metadata that only carries primaries;
    // a zero denominator would otherwise divide by zero in av_q2d.
    if (!meta->has_luminance || meta->max_luminance.den == 0) {
      continue;
    }
    const double nits = av_q2d(meta->max_luminance);
    if (nits > 0.0) {
      return static_cast<float>(nits);
    }
  }
  return 0.0f;
}

float VideoDecoder::dynamicPeakNits(const AVFrame *frame) {
  if (!frame) {
    return 0.0f;
  }
  for (int i = 0; i < frame->nb_side_data; ++i) {
    const AVFrameSideData *sd = frame->side_data[i];
    if (!sd || !sd->data) {
      continue;
    }

#if NAIKAV_HAVE_HDR10PLUS
    if (sd->type == AV_FRAME_DATA_DYNAMIC_HDR_PLUS) {
      const auto *hdr = reinterpret_cast<const AVDynamicHDRPlus *>(sd->data);
      if (hdr->num_windows < 1) {
        continue;
      }
      // Window 0 is the frame-wide window; the optional extra windows
      // describe sub-regions, which only a spatially varying tone curve
      // could use. maxscl is the largest linearized R, G or B in the
      // window, normalized so 1.0 is PQ's 10000-nit system peak.
      const AVHDRPlusColorTransformParams &w = hdr->params[0];
      double maxScl = 0.0;
      for (int c = 0; c < 3; ++c) {
        if (w.maxscl[c].den != 0) {
          maxScl = std::max(maxScl, av_q2d(w.maxscl[c]));
        }
      }
      if (maxScl > 0.0) {
        return static_cast<float>(std::min(maxScl, 1.0) * 10000.0);
      }
      // Some streams leave maxscl zeroed and carry only average_maxrgb.
      if (w.average_maxrgb.den != 0) {
        const double avg = av_q2d(w.average_maxrgb);
        if (avg > 0.0) {
          return static_cast<float>(std::min(avg, 1.0) * 10000.0);
        }
      }
      continue;
    }
#endif

#if NAIKAV_HAVE_DOVI_LEVELS
    if (sd->type == AV_FRAME_DATA_DOVI_METADATA) {
      const auto *dovi = reinterpret_cast<const AVDOVIMetadata *>(sd->data);
      // L1 is the per-frame luminance block: min/max/avg of the frame,
      // as 12-bit PQ code values.
      const AVDOVIDmData *dm = av_dovi_find_level(dovi, 1);
      if (!dm) {
        continue;
      }
      const double code = static_cast<double>(dm->l1.max_pq) / 4095.0;
      if (code > 0.0) {
        return static_cast<float>(naikav::video::pqEotf(code) * 10000.0);
      }
    }
#endif
  }
  return 0.0f;
}

float VideoDecoder::contentLightPeakNits(const AVFrame *frame) {
  if (!frame) {
    return 0.0f;
  }
  for (int i = 0; i < frame->nb_side_data; ++i) {
    const AVFrameSideData *sd = frame->side_data[i];
    if (!sd || sd->type != AV_FRAME_DATA_CONTENT_LIGHT_LEVEL || !sd->data) {
      continue;
    }
    const auto *meta =
        reinterpret_cast<const AVContentLightMetadata *>(sd->data);
    // MaxCLL is already in nits (unlike the mastering metadata's
    // rationals), and 0 is the encoder's "unknown", not a real peak.
    if (meta->MaxCLL > 0) {
      return static_cast<float>(meta->MaxCLL);
    }
  }
  return 0.0f;
}

void VideoDecoder::releaseHdrContexts() {
  if (m_hdrToRgbCtx) {
#if NAIKAV_HAVE_SWS_THREADED
    sws_free_context(&m_hdrToRgbCtx);
#else
    sws_freeContext(m_hdrToRgbCtx);
    m_hdrToRgbCtx = nullptr;
#endif
  }
  if (m_hdrRgbFrame) {
    av_frame_free(&m_hdrRgbFrame);
  }
  m_hdrTargetWidth = 0;
  m_hdrTargetHeight = 0;

  // The picture-adjustment context lives and dies with these: it is the
  // same kind of resource, allocated lazily by the same conversion step,
  // and nothing else in the decoder holds a reference to it.
  if (m_colorRgbCtx) {
#if NAIKAV_HAVE_SWS_THREADED
    sws_free_context(&m_colorRgbCtx);
#else
    sws_freeContext(m_colorRgbCtx);
    m_colorRgbCtx = nullptr;
#endif
  }
  m_colorSrcWidth = 0;
  m_colorSrcHeight = 0;
  m_colorSrcFormat = AV_PIX_FMT_NONE;
  m_colorDstFormat = AV_PIX_FMT_NONE;
  m_colorTargetWidth = 0;
  m_colorTargetHeight = 0;
}

void VideoDecoder::releaseOutBufferPool() {
  if (m_outBufferPool) {
    av_buffer_pool_uninit(&m_outBufferPool);
  }
  m_outPoolFmt = AV_PIX_FMT_NONE;
  m_outPoolWidth = 0;
  m_outPoolHeight = 0;
}

AVFrame *VideoDecoder::allocPooledVideoFrame(AVPixelFormat fmt, int width,
                                             int height) {
  if (width <= 0 || height <= 0 || fmt == AV_PIX_FMT_NONE) {
    return nullptr;
  }
  const int bufSize = av_image_get_buffer_size(fmt, width, height, 32);
  if (bufSize <= 0) {
    return nullptr;
  }
  if (!m_outBufferPool || m_outPoolFmt != fmt || m_outPoolWidth != width ||
      m_outPoolHeight != height) {
    releaseOutBufferPool();
    m_outBufferPool =
        av_buffer_pool_init(static_cast<size_t>(bufSize), nullptr);
    if (!m_outBufferPool) {
      return nullptr;
    }
    m_outPoolFmt = fmt;
    m_outPoolWidth = width;
    m_outPoolHeight = height;
  }
  AVFrame *frame = av_frame_alloc();
  if (!frame) {
    return nullptr;
  }
  AVBufferRef *buf = av_buffer_pool_get(m_outBufferPool);
  if (!buf) {
    av_frame_free(&frame);
    return nullptr;
  }
  frame->buf[0] = buf;
  frame->format = fmt;
  frame->width = width;
  frame->height = height;
  if (av_image_fill_arrays(frame->data, frame->linesize, buf->data, fmt, width,
                           height, 32) < 0) {
    av_frame_free(&frame);
    return nullptr;
  }
  return frame;
}

// HDR -> SDR path. Runs instead of the plain sws_scale fallback whenever
// the source carries a PQ or HLG transfer function.
//
// Two stages, because tone mapping only means anything in linear RGB:
//   1. swscale unpacks (and rescales) the source's HDR YUV into 16-bit
//      RGB. Still HDR-encoded -- this stage only undoes the YUV packing
//      and the chroma subsampling, not the transfer function.
//   2. ToneMapper converts transfer function and gamut, writing 8-bit
//      BT.709 RGB straight into the output frame.
//
// The output stays RGB24 rather than being packed back into YUV420P.
// The renderer uploads it as an RGB texture (see main.cpp), so a third
// full-frame conversion whose only purpose was to give the GPU
// something to convert back to RGB is gone: at 4K that pass measured
// 47 ms/frame on its own.
//
// Scaling happens in stage 1, so selecting a lower playback resolution
// also shrinks the per-pixel tone mapping work rather than adding to it.
void VideoDecoder::resolveFrameToneMap(
    const AVFrame *srcFrame, const naikav::video::HdrToneMapSettings &settings,
    const naikav::video::ColorAdjustSettings &color, ResolvedFrameToneMap &out,
    bool updateDynamicTracker) {
  out.colorAdjust = color;
  out.dstPeakNits =
      settings.targetPeakNits > 0.0f ? settings.targetPeakNits : 100.0f;
  out.transfer = hdrTransferOf(srcFrame);
  out.dynamicPeakNits = 0.0f;

  if (!settings.enabled || out.transfer == naikav::video::HdrTransfer::None) {
    out.transfer = naikav::video::HdrTransfer::None;
    out.srcPeakNits = naikav::video::kDefaultSourcePeakNits;
    if (updateDynamicTracker) {
      m_dynamicPeak.reset();
      m_lastFrameDynamicPeak = 0.0f;
    }
    return;
  }

  float masteringNits = masteringPeakNits(srcFrame);
  if (masteringNits <= 0.0f) {
    masteringNits = m_streamMasteringNits;
  }
  if (masteringNits <= 0.0f) {
    masteringNits = m_probedMasteringNits;
  }
  float contentLightNits = contentLightPeakNits(srcFrame);
  if (contentLightNits <= 0.0f) {
    contentLightNits = m_streamContentLightNits;
  }
  if (contentLightNits <= 0.0f) {
    contentLightNits = m_probedContentLightNits;
  }

  float dynamicPeak = 0.0f;
  if (settings.useDynamicMetadata && settings.sourcePeakNits <= 0.0f) {
    dynamicPeak = updateDynamicTracker
                      ? m_dynamicPeak.update(dynamicPeakNits(srcFrame))
                      : dynamicPeakNits(srcFrame);
  } else if (updateDynamicTracker) {
    m_dynamicPeak.reset();
  }
  if (updateDynamicTracker) {
    m_lastFrameDynamicPeak = dynamicPeak;
  }
  out.dynamicPeakNits = dynamicPeak;
  out.srcPeakNits = selectSourcePeakNits(settings.sourcePeakNits, masteringNits,
                                         contentLightNits, dynamicPeak);
}

bool VideoDecoder::toneMapFrame(
    const AVFrame *srcFrame, int targetW, int targetH,
    const naikav::video::HdrToneMapSettings &settings,
    const naikav::video::ColorAdjustSettings &color) {
  if (!srcFrame || targetW <= 0 || targetH <= 0) {
    return false;
  }

  ResolvedFrameToneMap resolved{};
  resolveFrameToneMap(srcFrame, settings, color, resolved, true);
  if (resolved.transfer == naikav::video::HdrTransfer::None) {
    return false;
  }

  const naikav::video::HdrTransfer transfer = resolved.transfer;
  const float srcPeak = resolved.srcPeakNits;
  // The picture adjustment rides along in the tables rather than as a
  // second pass over the frame -- see ToneMapper::configure(). The guard
  // inside configure() means passing it every frame costs a comparison,
  // not a rebuild.
  if (!m_toneMapper.configure(transfer, srcPeak, resolved.dstPeakNits, color)) {
    return false;
  }

  const AVPixelFormat outPixFmt =
      m_preferRgba32 ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB24;

  // Fast fused 10-bit 4:2:0 (P010LE / YUV420P10LE) -> RGB24/RGBA32 path:
  // eliminates the intermediate 4K RGB48 allocation (~50 MB) and
  // single-threaded swscale unpack pass (major win on both Windows and
  // Raspberry Pi 5).
  const AVPixelFormat srcPixFmt = static_cast<AVPixelFormat>(srcFrame->format);
  if ((srcPixFmt == AV_PIX_FMT_P010LE || srcPixFmt == AV_PIX_FMT_YUV420P10LE) &&
      (srcFrame->colorspace == AVCOL_SPC_BT2020_NCL ||
       srcFrame->colorspace == AVCOL_SPC_BT2020_CL ||
       srcFrame->colorspace == AVCOL_SPC_UNSPECIFIED)) {
    AVFrame *outFrame = allocPooledVideoFrame(outPixFmt, targetW, targetH);
    if (!outFrame) {
      return false;
    }
    outFrame->pts = srcFrame->pts;
    outFrame->pkt_dts = srcFrame->pkt_dts;
    outFrame->color_range = AVCOL_RANGE_JPEG;
    outFrame->colorspace = AVCOL_SPC_RGB;
    outFrame->color_primaries = AVCOL_PRI_BT709;
    outFrame->color_trc = AVCOL_TRC_BT709;

    const auto yuvFmt =
        (srcPixFmt == AV_PIX_FMT_P010LE)
            ? naikav::video::ToneMapper::Yuv10Format::P010LE
            : naikav::video::ToneMapper::Yuv10Format::YUV420P10LE;
    m_toneMapper.processYuv10(
        yuvFmt, srcFrame->data[0], srcFrame->linesize[0], srcFrame->data[1],
        srcFrame->linesize[1], srcFrame->data[2], srcFrame->linesize[2],
        srcFrame->width, srcFrame->height,
        srcFrame->color_range == AVCOL_RANGE_JPEG, outFrame->data[0],
        outFrame->linesize[0], targetW, targetH, m_preferRgba32);

    av_frame_unref(m_yuvFrame);
    av_frame_move_ref(m_yuvFrame, outFrame);
    av_frame_free(&outFrame);
    return true;
  }

  // sws_alloc_context() rather than sws_getContext(): the latter has no
  // way to set `threads`, and swscale only slices a conversion across
  // cores when it has a thread count and is driven through
  // sws_scale_frame(). Single-threaded, this unpack measured 95 ms on a
  // 4K frame -- more than the tone mapper itself.
#if NAIKAV_HAVE_SWS_THREADED
  if (!m_hdrToRgbCtx) {
    m_hdrToRgbCtx = sws_alloc_context();
    if (!m_hdrToRgbCtx) {
      std::cerr << "Error: Could not allocate HDR unpack context" << std::endl;
      return false;
    }
    // 0 means "one thread per core". The tone mapper below picks its own
    // worker count the same way; the two never run at the same time, so
    // they are not competing for the machine.
    m_hdrToRgbCtx->threads = 0;
  }

  {
    // The kernel follows the direction of the resample. At native
    // resolution nothing is scaled but the chroma planes, and bilinear is
    // the standard upsample there -- nearest measured only ~8 ms/frame
    // cheaper on a 4K frame, which buys nothing at a frame rate that is
    // unwatchable either way, in exchange for visible chroma blocking on
    // saturated edges. Downscaling -- the resolution selector's whole
    // purpose on a 4K source -- wants an area average, which antialiases
    // better than bicubic and measured ~16 ms/frame cheaper than it at
    // 4K -> 1080p. Bicubic is kept for upscaling, where an area average
    // has nothing to average over.
    if (targetW == srcFrame->width && targetH == srcFrame->height) {
      m_hdrToRgbCtx->flags = SWS_BILINEAR;
    } else if (targetW <= srcFrame->width && targetH <= srcFrame->height) {
      m_hdrToRgbCtx->flags = SWS_AREA;
    } else {
      m_hdrToRgbCtx->flags = SWS_BICUBIC;
    }
  }
#else
  // Legacy swscale (pre-FFmpeg 7.1, which is what a Raspberry Pi's system
  // FFmpeg still is). The context is opaque here, so the kernel goes in
  // through sws_getCachedContext() and there is no way to ask for more
  // than one thread -- this conversion is single-threaded, and on a 4K
  // frame that is the difference between roughly 27 ms and 95 ms. The
  // picture is identical; only the speed differs.
  int legacyFlags;
  if (targetW == srcFrame->width && targetH == srcFrame->height) {
    legacyFlags = SWS_BILINEAR;
  } else if (targetW <= srcFrame->width && targetH <= srcFrame->height) {
    legacyFlags = SWS_AREA;
  } else {
    legacyFlags = SWS_BICUBIC;
  }
#endif

  // In dynamic mode swscale takes every colour property off the frames
  // rather than from the context, so an HDR stream that leaves its
  // matrix unspecified would be unpacked with BT.601 coefficients and
  // arrive at the tone mapper with every colour already skewed. A PQ or
  // HLG transfer function means BT.2020 in practice; say so explicitly
  // on a reference rather than trusting the tag to be present. (The old
  // code did the same job with sws_setColorspaceDetails, which the
  // dynamic API no longer consults.)
  const AVFrame *unpackSrc = srcFrame;
  AVFrame *taggedSrc = nullptr;
  if (srcFrame->colorspace == AVCOL_SPC_UNSPECIFIED ||
      srcFrame->color_primaries == AVCOL_PRI_UNSPECIFIED) {
    taggedSrc = av_frame_alloc();
    if (taggedSrc && av_frame_ref(taggedSrc, srcFrame) >= 0) {
      if (taggedSrc->colorspace == AVCOL_SPC_UNSPECIFIED) {
        taggedSrc->colorspace = AVCOL_SPC_BT2020_NCL;
      }
      if (taggedSrc->color_primaries == AVCOL_PRI_UNSPECIFIED) {
        taggedSrc->color_primaries = AVCOL_PRI_BT2020;
      }
      unpackSrc = taggedSrc;
    } else if (taggedSrc) {
      av_frame_free(&taggedSrc);
    }
  }

  if (m_hdrRgbFrame &&
      (m_hdrTargetWidth != targetW || m_hdrTargetHeight != targetH)) {
    av_frame_free(&m_hdrRgbFrame);
  }

  if (!m_hdrRgbFrame) {
    m_hdrRgbFrame = av_frame_alloc();
    if (!m_hdrRgbFrame) {
      av_frame_free(&taggedSrc);
      return false;
    }
    m_hdrRgbFrame->format = AV_PIX_FMT_RGB48;
    m_hdrRgbFrame->width = targetW;
    m_hdrRgbFrame->height = targetH;
    if (av_frame_get_buffer(m_hdrRgbFrame, 32) < 0) {
      std::cerr << "Error: Could not allocate HDR intermediate frame"
                << std::endl;
      av_frame_free(&m_hdrRgbFrame);
      av_frame_free(&taggedSrc);
      return false;
    }
    m_hdrTargetWidth = targetW;
    m_hdrTargetHeight = targetH;
  }

  // Tagged every frame, not once at allocation: this intermediate has to
  // describe what it actually holds -- RGB, still on the source's
  // primaries and still PQ/HLG-encoded -- or swscale will helpfully
  // insert a primaries/transfer conversion of its own on top of the one
  // the tone mapper is about to do.
  m_hdrRgbFrame->colorspace = AVCOL_SPC_RGB;
  m_hdrRgbFrame->color_range = AVCOL_RANGE_JPEG;
  m_hdrRgbFrame->color_primaries = unpackSrc->color_primaries;
  m_hdrRgbFrame->color_trc = unpackSrc->color_trc;

  // Stage 1: HDR YUV -> 16-bit RGB at the playback resolution.
#if NAIKAV_HAVE_SWS_THREADED
  const int scaled = sws_scale_frame(m_hdrToRgbCtx, m_hdrRgbFrame, unpackSrc);
  av_frame_free(&taggedSrc);
  if (scaled < 0) {
    std::cerr << "Error: HDR unpack to RGB48 failed: " << scaled << std::endl;
    return false;
  }
#else
  // Legacy path: the context carries the formats and sizes, and colour
  // handling is told to the context rather than read off the frames --
  // so the BT.2020 coefficients an unspecified-matrix HDR stream needs
  // go in through sws_setColorspaceDetails() here, which is what the
  // frame tagging above achieves on the newer API.
  m_hdrToRgbCtx = sws_getCachedContext(
      m_hdrToRgbCtx, unpackSrc->width, unpackSrc->height,
      static_cast<AVPixelFormat>(unpackSrc->format), targetW, targetH,
      AV_PIX_FMT_RGB48, legacyFlags, nullptr, nullptr, nullptr);
  if (!m_hdrToRgbCtx) {
    std::cerr << "Error: Could not allocate HDR unpack context" << std::endl;
    av_frame_free(&taggedSrc);
    return false;
  }
  {
    const int *invTable = sws_getCoefficients(SWS_CS_BT2020);
    const int *table = sws_getCoefficients(SWS_CS_ITU709);
    int srcRange = (unpackSrc->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
    int dstRange = 1; // RGB output is always full range
    int brightness = 0, contrast = 1 << 16, saturation = 1 << 16;
    sws_setColorspaceDetails(m_hdrToRgbCtx, invTable, srcRange, table, dstRange,
                             brightness, contrast, saturation);
  }
  const int scaled = sws_scale(m_hdrToRgbCtx, unpackSrc->data,
                               unpackSrc->linesize, 0, unpackSrc->height,
                               m_hdrRgbFrame->data, m_hdrRgbFrame->linesize);
  av_frame_free(&taggedSrc);
  if (scaled < 0) {
    std::cerr << "Error: HDR unpack to RGB48 failed: " << scaled << std::endl;
    return false;
  }
#endif

  // A fresh output frame per call, matching the plain rescale path
  // below: the decoded-frame queue holds references to what came before,
  // so the buffer the mapper writes into cannot be recycled while a
  // previously delivered frame is still in flight.
  AVFrame *outFrame = allocPooledVideoFrame(outPixFmt, targetW, targetH);
  if (!outFrame) {
    return false;
  }
  outFrame->pts = srcFrame->pts;
  outFrame->pkt_dts = srcFrame->pkt_dts;
  // Deliberately NOT copied from the source: after tone mapping this
  // really is BT.709 SDR, and mislabeling it BT.2020/PQ here would make
  // the renderer apply a second, wrong conversion.
  outFrame->color_range = AVCOL_RANGE_JPEG;
  outFrame->colorspace = AVCOL_SPC_RGB;
  outFrame->color_primaries = AVCOL_PRI_BT709;
  outFrame->color_trc = AVCOL_TRC_BT709;

  // Stage 2: the actual tone map, straight into the output frame.
  m_toneMapper.process(m_hdrRgbFrame->data[0], m_hdrRgbFrame->linesize[0],
                       outFrame->data[0], outFrame->linesize[0], targetW,
                       targetH, 0, m_preferRgba32);

  av_frame_unref(m_yuvFrame);
  av_frame_move_ref(m_yuvFrame, outFrame);
  av_frame_free(&outFrame);
  return true;
}

#if !NAIKAV_HAVE_SWS_THREADED
// Which YUV -> RGB coefficients a frame's colorspace tag calls for.
//
// swscale defaults to BT.601 when it is not told otherwise, and putting
// BT.601 coefficients through a BT.709 HD source is a visible hue error
// -- greens and reds land in the wrong place. The plain YUV path never
// had to care, because it stays in YUV and hands SDL the tag to convert
// from (see getSDLColorspace in main.cpp); the moment this path converts
// to RGB itself, the choice becomes ours to get right.
//
// The unspecified case mirrors getSDLColorspace's fallback exactly, so
// that switching the picture adjustment on does not change the
// colorimetry of a stream that never declared any.
static int swsColorspaceFor(const AVFrame *frame) {
  switch (frame->colorspace) {
  case AVCOL_SPC_BT709:
    return SWS_CS_ITU709;
  case AVCOL_SPC_BT2020_NCL:
  case AVCOL_SPC_BT2020_CL:
    return SWS_CS_BT2020;
  case AVCOL_SPC_BT470BG:
  case AVCOL_SPC_SMPTE170M:
    return SWS_CS_SMPTE170M;
  case AVCOL_SPC_SMPTE240M:
    return SWS_CS_SMPTE240M;
  default:
    return (frame->width >= 1280 || frame->height >= 720) ? SWS_CS_ITU709
                                                          : SWS_CS_SMPTE170M;
  }
}
#endif // !NAIKAV_HAVE_SWS_THREADED

// Picture-adjustment path for frames the tone mapper does not handle:
// SDR sources, and HDR ones with tone mapping switched off. Runs instead
// of the plain sws_scale fallback whenever a slider has been moved off
// neutral.
//
// Output is RGB24, not YUV420P, which is the same choice toneMapFrame()
// makes and for the same two reasons. The adjustment is defined on
// gamma-encoded R'G'B' (see ColorAdjust.hpp) and applying it in
// subsampled YUV would need a chroma upsample first, which costs more
// than converting outright; and the renderer already uploads RGB24
// directly, so there is no conversion back.
//
// Cost is one swscale pass plus a few float ops per pixel. It is paid
// only while the adjustment is active: at neutral, convertFrame() never
// calls this and the frame keeps its zero-copy or YUV420P route.
bool VideoDecoder::colorAdjustFrame(
    const AVFrame *srcFrame, int targetW, int targetH,
    const naikav::video::ColorAdjustSettings &color) {
  if (!srcFrame || targetW <= 0 || targetH <= 0) {
    return false;
  }
  if (!m_colorAdjuster.configure(color)) {
    // Neutral after clamping. Refusing here rather than producing an
    // untouched RGB24 frame keeps the caller on the cheaper YUV path.
    return false;
  }

  // sws_alloc_context() rather than sws_getContext(), for the reason
  // toneMapFrame() gives: only the former exposes `threads`, and swscale
  // slices a conversion across cores only when it has a thread count and
  // is driven through sws_scale_frame(). This conversion is the whole
  // added cost of the picture adjustment on a non-tone-mapped source, and
  // single-threaded on a 4K frame that is tens of milliseconds -- past
  // the frame budget on its own, which is what turns a slider drag into
  // dropped frames.
  const AVPixelFormat dstPixFmt =
      m_preferRgba32 ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB24;

#if NAIKAV_HAVE_SWS_THREADED
  if (!m_colorRgbCtx) {
    m_colorRgbCtx = sws_alloc_context();
    if (!m_colorRgbCtx) {
      std::cerr << "Error: Could not allocate colour adjustment context"
                << std::endl;
      return false;
    }
    m_colorRgbCtx->threads = 0; // one thread per core
  }

  // Kernel by direction, the same three cases and the same reasoning as
  // the HDR unpack: nothing but chroma is resampled at native size,
  // an area average is both better and cheaper when downscaling, and
  // bicubic is for the upscale that has nothing to average over.
  if (targetW == srcFrame->width && targetH == srcFrame->height) {
    m_colorRgbCtx->flags = SWS_BILINEAR;
  } else if (targetW <= srcFrame->width && targetH <= srcFrame->height) {
    m_colorRgbCtx->flags = SWS_AREA;
  } else {
    m_colorRgbCtx->flags = SWS_BICUBIC;
  }
#else
  // Legacy swscale: the context is opaque, the kernel goes in through
  // sws_getCachedContext(), and there is no way to ask for more than one
  // thread. Same picture, slower.
  int legacyFlags;
  if (targetW == srcFrame->width && targetH == srcFrame->height) {
    legacyFlags = SWS_BILINEAR;
  } else if (targetW <= srcFrame->width && targetH <= srcFrame->height) {
    legacyFlags = SWS_AREA;
  } else {
    legacyFlags = SWS_BICUBIC;
  }
  const AVPixelFormat srcFormat = static_cast<AVPixelFormat>(srcFrame->format);
  m_colorRgbCtx = sws_getCachedContext(
      m_colorRgbCtx, srcFrame->width, srcFrame->height, srcFormat, targetW,
      targetH, dstPixFmt, legacyFlags, nullptr, nullptr, nullptr);
  if (!m_colorRgbCtx) {
    std::cerr << "Error: Could not allocate colour adjustment context"
              << std::endl;
    return false;
  }
  {
    // swscale defaults to BT.601 when it is not told otherwise, and
    // BT.601 coefficients through a BT.709 HD source is a visible hue
    // error. The plain YUV path never had to care -- it stays in YUV and
    // hands SDL the tag to convert from (getSDLColorspace in main.cpp) --
    // but the moment this path converts to RGB itself the choice is ours.
    const int *invTable = sws_getCoefficients(swsColorspaceFor(srcFrame));
    const int *table = sws_getCoefficients(SWS_CS_ITU709);
    const int srcRange = (srcFrame->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
    const int dstRange = 1; // RGB output is always full range
    // Neutral brightness/contrast/saturation on purpose. swscale has
    // knobs of the same name, but they act on the YUV values with no
    // defined colour model behind them; the adjustment this path exists
    // for is applied afterwards, in encoded RGB, where it means the same
    // thing as it does on the HDR path.
    sws_setColorspaceDetails(m_colorRgbCtx, invTable, srcRange, table, dstRange,
                             0, 1 << 16, 1 << 16);
  }
#endif

  m_colorSrcWidth = srcFrame->width;
  m_colorSrcHeight = srcFrame->height;
  m_colorSrcFormat = static_cast<AVPixelFormat>(srcFrame->format);
  m_colorDstFormat = dstPixFmt;
  m_colorTargetWidth = targetW;
  m_colorTargetHeight = targetH;

  AVFrame *outFrame = allocPooledVideoFrame(dstPixFmt, targetW, targetH);
  if (!outFrame) {
    return false;
  }
  outFrame->pts = srcFrame->pts;
  outFrame->pkt_dts = srcFrame->pkt_dts;
  outFrame->color_range = AVCOL_RANGE_JPEG;
  outFrame->colorspace = AVCOL_SPC_RGB;
  outFrame->color_primaries = srcFrame->color_primaries;
  outFrame->color_trc = srcFrame->color_trc;

#if NAIKAV_HAVE_SWS_THREADED
  // The dynamic API takes every colour property off the frames rather
  // than from the context, so a stream that leaves its matrix
  // unspecified would be converted with BT.601 coefficients -- a visible
  // hue error on any BT.709 HD source. Say what it is explicitly, on a
  // reference, using the same size-based fallback getSDLColorspace()
  // applies, so that switching the adjustment on cannot change the
  // colorimetry of a stream that never declared any.
  const AVFrame *convertSrc = srcFrame;
  AVFrame *taggedSrc = nullptr;
  if (srcFrame->colorspace == AVCOL_SPC_UNSPECIFIED) {
    taggedSrc = av_frame_alloc();
    if (taggedSrc && av_frame_ref(taggedSrc, srcFrame) >= 0) {
      taggedSrc->colorspace =
          (srcFrame->width >= 1280 || srcFrame->height >= 720)
              ? AVCOL_SPC_BT709
              : AVCOL_SPC_SMPTE170M;
      convertSrc = taggedSrc;
    } else if (taggedSrc) {
      av_frame_free(&taggedSrc);
    }
  }

  const int scaled = sws_scale_frame(m_colorRgbCtx, outFrame, convertSrc);
  av_frame_free(&taggedSrc);
#else
  const int scaled =
      sws_scale(m_colorRgbCtx, srcFrame->data, srcFrame->linesize, 0,
                srcFrame->height, outFrame->data, outFrame->linesize);
#endif
  if (scaled < 0) {
    std::cerr << "Error: colour adjustment unpack to RGB24 failed: " << scaled
              << std::endl;
    av_frame_free(&outFrame);
    return false;
  }

  if (m_preferRgba32) {
    m_colorAdjuster.processRgba32(outFrame->data[0], outFrame->linesize[0],
                                  targetW, targetH);
  } else {
    m_colorAdjuster.processRgb24(outFrame->data[0], outFrame->linesize[0],
                                 targetW, targetH);
  }

  av_frame_unref(m_yuvFrame);
  av_frame_move_ref(m_yuvFrame, outFrame);
  av_frame_free(&outFrame);
  return true;
}

bool VideoDecoder::convertFrame(
    ResolutionOption option, const naikav::video::HdrToneMapSettings &toneMap,
    int displayWidth, int displayHeight,
    const naikav::video::ColorAdjustSettings &colorAdjust) {
  struct ConvertTimeTracker {
    std::chrono::steady_clock::time_point start =
        std::chrono::steady_clock::now();
    MetricRing<256> &ring;
    std::atomic<float> &lastUs;
    bool enabled;
    ConvertTimeTracker(MetricRing<256> &r, std::atomic<float> &last, bool e)
        : ring(r), lastUs(last), enabled(e) {}
    ~ConvertTimeTracker() {
      auto end = std::chrono::steady_clock::now();
      float us = static_cast<float>(
          std::chrono::duration_cast<std::chrono::microseconds>(end - start)
              .count());
      lastUs.store(us, std::memory_order_relaxed);
      if (enabled) {
        ring.record(us);
      }
    }
  } tracker_guard(m_convertTimeRing, m_lastConvertUs,
                  m_profilingEnabled.load(std::memory_order_relaxed));

  if (!m_codecCtx || !m_decodedFrame || m_decodedFrame->width <= 0 ||
      m_decodedFrame->height <= 0) {
    return false;
  }

  captureFrameColorMetadata(m_decodedFrame);

  int nativeW = m_decodedFrame->width;
  int nativeH = m_decodedFrame->height;
  int targetW = nativeW;
  int targetH = nativeH;
  getTargetDimensions(option, nativeW, nativeH, targetW, targetH);
  bool isTargetOriginal = (targetW == nativeW && targetH == nativeH);

  const bool wantsToneMap =
      toneMap.enabled &&
      hdrTransferOf(m_decodedFrame) != naikav::video::HdrTransfer::None;
  const bool wantsColorAdjust = colorAdjust.requiresSoftwareConversion();

  ResolvedFrameToneMap resolved{};
  resolveFrameToneMap(m_decodedFrame, toneMap, colorAdjust, resolved,
                      (m_gpuZeroCopyEnabled || m_gpuShaderToneMapEnabled));
  m_lastResolvedToneMap = resolved;

#ifdef _WIN32
  // GPU-resident zero-copy path for D3D11VA hardware frames: skip
  // av_hwframe_transfer_data() completely and keep the ID3D11Texture2D in VRAM.
  if (m_gpuZeroCopyEnabled && m_decodedFrame->format == AV_PIX_FMT_D3D11 &&
      m_decodedFrame->data[0]) {
    av_frame_unref(m_yuvFrame);
    if (av_frame_ref(m_yuvFrame, m_decodedFrame) < 0) {
      return false;
    }
    m_allocatedWidth = m_decodedFrame->width;
    m_allocatedHeight = m_decodedFrame->height;
    m_allocatedFormat = static_cast<AVPixelFormat>(m_decodedFrame->format);
    m_allocatedTargetWidth = targetW;
    m_allocatedTargetHeight = targetH;
    m_lastFrameToneMapped = wantsToneMap;
    m_lastFrameColorAdjusted = !colorAdjust.isNeutral();
    m_adaptiveScale.reset();
    av_frame_unref(m_decodedFrame);
    return true;
  }
#endif
#ifdef __linux__
  // GPU-resident zero-copy path for VA-API hardware frames: skip
  // av_hwframe_transfer_data() completely and keep the VASurface in VRAM for
  // VaapiEglProcessor to import via DRM_PRIME / EGL_LINUX_DMA_BUF_EXT.
  // Note: Intel iHD uses sequential 0-based VASurfaceIDs, so data[3] may be 0
  // (nullptr) for a valid surface; check hw_frames_ctx and != 0xFFFFFFFFu.
  if (m_gpuZeroCopyEnabled && m_decodedFrame->format == AV_PIX_FMT_VAAPI &&
      m_decodedFrame->hw_frames_ctx &&
      reinterpret_cast<uintptr_t>(m_decodedFrame->data[3]) != 0xFFFFFFFFu) {
    av_frame_unref(m_yuvFrame);
    if (av_frame_ref(m_yuvFrame, m_decodedFrame) < 0) {
      return false;
    }
    m_allocatedWidth = m_decodedFrame->width;
    m_allocatedHeight = m_decodedFrame->height;
    m_allocatedFormat = static_cast<AVPixelFormat>(m_decodedFrame->format);
    m_allocatedTargetWidth = targetW;
    m_allocatedTargetHeight = targetH;
    m_lastFrameToneMapped = wantsToneMap;
    m_lastFrameColorAdjusted = !colorAdjust.isNeutral();
    m_adaptiveScale.reset();
    av_frame_unref(m_decodedFrame);
    return true;
  }
#endif

  AVFrame *srcFrame = m_decodedFrame;
  AVFrame *tempCpuFrame = nullptr;

  // Check if the decoded frame is a hardware surface frame
  if (m_decodedFrame->hw_frames_ctx ||
      isHardwarePixelFormat(
          static_cast<AVPixelFormat>(m_decodedFrame->format))) {
    tempCpuFrame = av_frame_alloc();
    if (!tempCpuFrame) {
      return false;
    }
    int err = av_hwframe_transfer_data(tempCpuFrame, m_decodedFrame, 0);
    if (err < 0) {
      av_frame_free(&tempCpuFrame);
      std::cerr << "Error: Failed to transfer hardware frame to CPU: " << err
                << std::endl;
      if (fallbackToSoftware()) {
        // Fallback succeeded, print message and let next frames decode in
        // software
      }
      return false;
    }
    av_frame_copy_props(tempCpuFrame, m_decodedFrame);
    srcFrame = tempCpuFrame;
    nativeW = srcFrame->width;
    nativeH = srcFrame->height;
    targetW = nativeW;
    targetH = nativeH;
    getTargetDimensions(option, nativeW, nativeH, targetW, targetH);
    isTargetOriginal = (targetW == nativeW && targetH == nativeH);
    resolveFrameToneMap(srcFrame, toneMap, colorAdjust, m_lastResolvedToneMap,
                        m_gpuShaderToneMapEnabled);
  }

  // GPU-shader passthrough for CPU planar/semi-planar frames:
  // 1) Any HDR or color-adjusted YUV/10-bit frame (e.g. libdav1d AV1 HDR)
  // 2) Un-tone-mapped 10-bit YUV420P10LE (or P010LE when SDL native P010 is
  // absent,
  //    e.g. Dolby Vision software decode with unspecified transfer),
  //    eliminating the ~24 ms CPU sws_scale_frame 10-bit->8-bit conversion.
  const AVPixelFormat cpuFmt = static_cast<AVPixelFormat>(srcFrame->format);
  const bool gpuShader10BitPassthrough =
      (cpuFmt == AV_PIX_FMT_YUV420P10LE) ||
      (cpuFmt == AV_PIX_FMT_P010LE && !m_nativeP010Supported);
  if (m_gpuShaderToneMapEnabled &&
      ((wantsToneMap || wantsColorAdjust) || gpuShader10BitPassthrough) &&
      (cpuFmt == AV_PIX_FMT_YUV420P10LE || cpuFmt == AV_PIX_FMT_P010LE ||
       cpuFmt == AV_PIX_FMT_NV12 || cpuFmt == AV_PIX_FMT_YUV420P ||
       cpuFmt == AV_PIX_FMT_YUVJ420P)) {
    av_frame_unref(m_yuvFrame);
    if (av_frame_ref(m_yuvFrame, srcFrame) < 0) {
      if (tempCpuFrame) {
        av_frame_free(&tempCpuFrame);
      }
      return false;
    }
    m_allocatedWidth = srcFrame->width;
    m_allocatedHeight = srcFrame->height;
    m_allocatedFormat = cpuFmt;
    m_allocatedTargetWidth = targetW;
    m_allocatedTargetHeight = targetH;
    m_lastFrameToneMapped = wantsToneMap;
    m_lastFrameColorAdjusted = !colorAdjust.isNeutral();
    m_adaptiveScale.reset();
    if (tempCpuFrame) {
      av_frame_free(&tempCpuFrame);
    }
    av_frame_unref(m_decodedFrame);
    return true;
  }

  bool useNative =
      isTargetOriginal && !wantsToneMap && !wantsColorAdjust &&
      (srcFrame->format == AV_PIX_FMT_YUV420P ||
       srcFrame->format == AV_PIX_FMT_YUVJ420P ||
       srcFrame->format == AV_PIX_FMT_NV12 ||
       srcFrame->format == AV_PIX_FMT_NV21 ||
       (m_nativeP010Supported && srcFrame->format == AV_PIX_FMT_P010LE));

  if (wantsToneMap) {
    // Tone mapping is the most expensive stage left in the pipeline and
    // its cost is strictly per output pixel, so there is nothing to be
    // gained from mapping more pixels than the window can show -- the
    // letterbox blit would only throw them away again. Deliberately
    // scoped to this branch: the plain rescale path below has to produce
    // exactly the resolution the selector asked for, and its
    // native-passthrough decision was already made above using the
    // uncapped size.
    //
    // Known limitation: the new size only takes effect on the next
    // decoded frame, so enlarging the window while paused leaves the
    // frame on screen upscaled from the size it was mapped at until
    // playback resumes. Re-decoding on resize would mean a seek per
    // window-drag, which is the worse trade.
    capToDisplaySize(targetW, targetH, displayWidth, displayHeight);
    if (toneMap.adaptiveResolution) {
      applyAdaptiveScale(targetW, targetH, m_adaptiveScale.scale());
    } else {
      // So turning the setting back on mid-playback starts from a clean
      // slate rather than from whatever the scale had drifted to.
      m_adaptiveScale.reset();
    }

    const auto toneMapStart = std::chrono::steady_clock::now();
    if (toneMapFrame(srcFrame, targetW, targetH, toneMap, colorAdjust)) {
      if (toneMap.adaptiveResolution) {
        const double toneMapMs =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - toneMapStart)
                .count();
        m_adaptiveScale.update(toneMapMs, m_frameBudgetMs);
      }
      // Report the source format, matching what the plain rescale path
      // below records -- the diagnostics HUD is describing the incoming
      // stream, not the intermediate buffers. Set only on success, since
      // the fallback path keys its context rebuild off this same field.
      m_allocatedFormat = static_cast<AVPixelFormat>(srcFrame->format);
      m_allocatedWidth = srcFrame->width;
      m_allocatedHeight = srcFrame->height;
      m_allocatedTargetWidth = targetW;
      m_allocatedTargetHeight = targetH;
      m_lastFrameToneMapped = true;
      m_lastFrameColorAdjusted = !colorAdjust.isNeutral();
      if (tempCpuFrame) {
        av_frame_free(&tempCpuFrame);
      }
      av_frame_unref(m_decodedFrame);
      return true;
    }

    // Tone mapping failed (allocation, or an unsupported conversion).
    // Fall through to the plain rescale rather than dropping the frame:
    // a washed-out picture still beats no picture, and the HUD will say
    // tone mapping is inactive.
    std::cerr << "Warning: HDR tone mapping unavailable for this frame; "
                 "falling back to direct conversion"
              << std::endl;
  }
  m_lastFrameToneMapped = false;
  m_lastFrameColorAdjusted = false;

  if (wantsColorAdjust) {
    // Capped to the display area for the same reason the tone-map branch
    // above is: the cost here is strictly per output pixel, and the
    // letterbox blit throws away anything larger than the window can
    // show, so converting a full 4K frame for a 1080p window is work
    // spent on pixels nobody sees. Measured on a 4K source with
    // saturation off neutral, that was 42 ms a frame uncapped against
    // roughly a quarter of that into a 1080p window -- the difference
    // between dropping frames while a slider is being dragged and not.
    //
    // This does mean an active adjustment can hand back fewer pixels
    // than the resolution selector asked for, which the plain YUV path
    // never does. The trade is the same one the tone mapper already
    // makes, and getPlaybackWidth()/Height() report what was really
    // produced, so the HUD stays honest about it.
    capToDisplaySize(targetW, targetH, displayWidth, displayHeight);
    if (colorAdjustFrame(srcFrame, targetW, targetH, colorAdjust)) {
      m_allocatedFormat = static_cast<AVPixelFormat>(srcFrame->format);
      m_allocatedWidth = srcFrame->width;
      m_allocatedHeight = srcFrame->height;
      m_allocatedTargetWidth = targetW;
      m_allocatedTargetHeight = targetH;
      m_lastFrameColorAdjusted = true;
      if (tempCpuFrame) {
        av_frame_free(&tempCpuFrame);
      }
      av_frame_unref(m_decodedFrame);
      return true;
    }

    // Same fallthrough reasoning as the tone-map path: an unadjusted
    // picture beats no picture, and the HUD reports that the adjustment
    // is not active rather than claiming it is.
    std::cerr << "Warning: colour adjustment unavailable for this frame; "
                 "falling back to direct conversion"
              << std::endl;
  }

  if (useNative) {
    // Keep track of the format/resolution for native frames
    m_allocatedWidth = srcFrame->width;
    m_allocatedHeight = srcFrame->height;
    m_allocatedFormat = static_cast<AVPixelFormat>(srcFrame->format);
    m_allocatedTargetWidth = targetW;
    m_allocatedTargetHeight = targetH;
    m_lastFrameColorAdjusted = !colorAdjust.isNeutral();

    av_frame_unref(m_yuvFrame);

    // Support dummy/mock frames in unit tests that have no buffers allocated
    if (!srcFrame->buf[0] && !srcFrame->data[0]) {
      m_yuvFrame->width = srcFrame->width;
      m_yuvFrame->height = srcFrame->height;
      m_yuvFrame->format = srcFrame->format;
      if (tempCpuFrame) {
        av_frame_free(&tempCpuFrame);
      }
      av_frame_unref(m_decodedFrame);
      return true;
    }

    int err = av_frame_ref(m_yuvFrame, srcFrame);
    if (err < 0) {
      std::cerr << "Error: Failed to reference native frame: " << err
                << std::endl;
      if (tempCpuFrame) {
        av_frame_free(&tempCpuFrame);
      }
      return false;
    }

    if (tempCpuFrame) {
      av_frame_free(&tempCpuFrame);
    }
    av_frame_unref(m_decodedFrame);
    return true;
  }

  // Fallback / scaling path: multi-threaded conversion and resize to YUV420P
#ifdef __linux__
  // On Linux (without GPU 10-bit shader passthrough), non-native 10/12-bit
  // formats already require CPU sws_scale_frame(). Cap output to the display
  // size (matching the HDR tone-map / color-adjust branches above) so 4K/8K
  // 10-bit SDR streams avoid converting and uploading pixels the window drops.
  if (!m_gpuShaderToneMapEnabled && option == ResolutionOption::ORIGINAL &&
      displayWidth > 0 && displayHeight > 0 &&
      (srcFrame->format == AV_PIX_FMT_YUV420P10LE ||
       srcFrame->format == AV_PIX_FMT_P010LE ||
       srcFrame->format == AV_PIX_FMT_YUV420P12LE)) {
    capToDisplaySize(targetW, targetH, displayWidth, displayHeight);
  }
#endif
  if (srcFrame->width != m_allocatedWidth ||
      srcFrame->height != m_allocatedHeight ||
      srcFrame->format != m_allocatedFormat ||
      targetW != m_allocatedTargetWidth || targetH != m_allocatedTargetHeight ||
      !m_swsCtx) {
#if NAIKAV_HAVE_SWS_THREADED
    SwsContext *newSwsCtx = sws_alloc_context();
    if (newSwsCtx) {
      newSwsCtx->threads = 0;
      if (targetW == srcFrame->width && targetH == srcFrame->height) {
        newSwsCtx->flags = SWS_BILINEAR;
      } else if (targetW <= srcFrame->width && targetH <= srcFrame->height) {
        newSwsCtx->flags = SWS_AREA;
      } else {
        newSwsCtx->flags = SWS_BICUBIC;
      }
    }
#else
    SwsContext *newSwsCtx = sws_getContext(
        srcFrame->width, srcFrame->height,
        static_cast<AVPixelFormat>(srcFrame->format), targetW, targetH,
        AV_PIX_FMT_YUV420P, SWS_BICUBIC, nullptr, nullptr, nullptr);
#endif
    if (!newSwsCtx) {
      std::cerr << "Error: Could not allocate scaling context" << std::endl;
      if (tempCpuFrame) {
        av_frame_free(&tempCpuFrame);
      }
      return false;
    }

    if (m_swsCtx) {
#if NAIKAV_HAVE_SWS_THREADED
      sws_free_context(&m_swsCtx);
#else
      sws_freeContext(m_swsCtx);
#endif
    }
    m_swsCtx = newSwsCtx;
    m_allocatedWidth = srcFrame->width;
    m_allocatedHeight = srcFrame->height;
    m_allocatedFormat = static_cast<AVPixelFormat>(srcFrame->format);
    m_allocatedTargetWidth = targetW;
    m_allocatedTargetHeight = targetH;
  }

  m_yuvBufferSize =
      av_image_get_buffer_size(AV_PIX_FMT_YUV420P, targetW, targetH, 1);

  AVFrame *scaledFrame =
      allocPooledVideoFrame(AV_PIX_FMT_YUV420P, targetW, targetH);
  if (!scaledFrame) {
    if (tempCpuFrame) {
      av_frame_free(&tempCpuFrame);
    }
    return false;
  }

  scaledFrame->pts = srcFrame->pts;
  scaledFrame->pkt_dts = srcFrame->pkt_dts;
  scaledFrame->color_range = srcFrame->color_range;
  scaledFrame->colorspace = srcFrame->colorspace;
  scaledFrame->color_primaries = srcFrame->color_primaries;
  scaledFrame->color_trc = srcFrame->color_trc;

#if NAIKAV_HAVE_SWS_THREADED
  const AVFrame *scaleSrc = srcFrame;
  AVFrame *taggedScaleSrc = nullptr;
  if (srcFrame->colorspace == AVCOL_SPC_UNSPECIFIED) {
    taggedScaleSrc = av_frame_alloc();
    if (taggedScaleSrc && av_frame_ref(taggedScaleSrc, srcFrame) >= 0) {
      taggedScaleSrc->colorspace =
          (srcFrame->width >= 1280 || srcFrame->height >= 720)
              ? AVCOL_SPC_BT709
              : AVCOL_SPC_SMPTE170M;
      scaleSrc = taggedScaleSrc;
    } else if (taggedScaleSrc) {
      av_frame_free(&taggedScaleSrc);
    }
  }
  const int scaleRet = sws_scale_frame(m_swsCtx, scaledFrame, scaleSrc);
  av_frame_free(&taggedScaleSrc);
  if (scaleRet < 0) {
    std::cerr << "Error: Failed to scale frame: " << scaleRet << std::endl;
    av_frame_free(&scaledFrame);
    if (tempCpuFrame) {
      av_frame_free(&tempCpuFrame);
    }
    return false;
  }
#else
  sws_scale(m_swsCtx, srcFrame->data, srcFrame->linesize, 0, srcFrame->height,
            scaledFrame->data, scaledFrame->linesize);
#endif

  av_frame_unref(m_yuvFrame);
  av_frame_move_ref(m_yuvFrame, scaledFrame);
  av_frame_free(&scaledFrame);

  if (tempCpuFrame) {
    av_frame_free(&tempCpuFrame);
  }
  m_lastFrameColorAdjusted = !colorAdjust.isNeutral();
  av_frame_unref(m_decodedFrame);
  return true;
}

bool VideoDecoder::isHardwareDecoder(const AVCodec *codec) noexcept {
  if (!codec || !codec->name)
    return false;
  std::string name(codec->name);
  return name.find("_qsv") != std::string::npos ||
         name.find("_cuvid") != std::string::npos ||
         name.find("_d3d11va") != std::string::npos ||
         name.find("_dxva2") != std::string::npos ||
         name.find("_vaapi") != std::string::npos ||
         name.find("_v4l2m2m") != std::string::npos ||
         name.find("_videotoolbox") != std::string::npos;
}

bool VideoDecoder::isHardwarePixelFormat(AVPixelFormat fmt) {
  return fmt == AV_PIX_FMT_VDPAU || fmt == AV_PIX_FMT_DXVA2_VLD ||
         fmt == AV_PIX_FMT_VAAPI || fmt == AV_PIX_FMT_D3D11VA_VLD ||
         fmt == AV_PIX_FMT_D3D11 || fmt == AV_PIX_FMT_DRM_PRIME ||
         fmt == AV_PIX_FMT_CUDA || fmt == AV_PIX_FMT_QSV ||
         fmt == AV_PIX_FMT_VIDEOTOOLBOX || fmt == AV_PIX_FMT_MEDIACODEC ||
         fmt == AV_PIX_FMT_OPENCL || fmt == AV_PIX_FMT_VULKAN;
}

namespace {
// A session that fails again immediately after being reopened isn't
// recovering -- cap how many times we retry before giving up on hardware
// for this playback session, so a persistently broken decoder can't loop
// forever re-opening itself instead of falling back to software.
constexpr int kMaxHardwareRecoveryAttempts = 2;
} // namespace

bool VideoDecoder::recoverHardwareDecoder() {
  if (m_hardwareRecoveryAttempts < kMaxHardwareRecoveryAttempts) {
    m_hardwareRecoveryAttempts++;
    if (reopenHardwareDecoder()) {
      std::cout << "Recovered hardware decoder with a fresh session (attempt "
                << m_hardwareRecoveryAttempts << ")." << std::endl;
      return true;
    }
  }
  g_disableHardwareDecoders = true; // Permanently disable hardware decoders for
                                    // session to prevent driver loops
  return fallbackToSoftware();
}

bool VideoDecoder::reopenHardwareDecoder() {
  if (!m_codecCtx || !m_codecCtx->codec || !m_codecCtx->codec->name)
    return false;

  // Re-resolve the canonical registered codec by name rather than reusing
  // m_codecCtx->codec directly: AVCodec* is meant to be treated as an opaque
  // singleton looked up from FFmpeg's codec list, not a pointer to carry
  // across a context free/realloc cycle.
  const AVCodec *codec = avcodec_find_decoder_by_name(m_codecCtx->codec->name);
  if (!codec)
    return false;

  // Free the old context first to ensure complete teardown of old threads and
  // buffers
  avcodec_free_context(&m_codecCtx);
  if (m_decodedFrame) {
    av_frame_unref(m_decodedFrame);
  }
  if (m_yuvFrame) {
    av_frame_unref(m_yuvFrame);
  }

  AVCodecContext *ctx = avcodec_alloc_context3(codec);
  if (!ctx)
    return false;

  if (avcodec_parameters_to_context(ctx, m_codecParams) < 0) {
    avcodec_free_context(&ctx);
    return false;
  }

  ctx->thread_count = 1;
  ctx->thread_type = 0;
  ctx->pkt_timebase = m_timeBase;
  if (m_hwDeviceCtx) {
    ctx->hw_device_ctx = av_buffer_ref(m_hwDeviceCtx);
    ctx->opaque = this;
    ctx->get_format = selectHwPixelFormat;
    m_hwNegotiatedActive = true;
  }

  if (avcodec_open2(ctx, codec, nullptr) < 0) {
    avcodec_free_context(&ctx);
    return false;
  }

  m_codecCtx = ctx;
  m_consecutiveEagainCount = 0; // Reset consecutive EAGAIN count on reopen
  return true;
}

bool VideoDecoder::fallbackToSoftware() {
  // Use m_codecParams->codec_id as fallback source in case m_codecCtx was
  // already freed by reopenHardwareDecoder
  AVCodecID codecId =
      m_codecParams ? m_codecParams->codec_id : AV_CODEC_ID_H264;

  if (m_codecCtx) {
    avcodec_free_context(&m_codecCtx);
  }
  if (m_hwDeviceCtx) {
    av_buffer_unref(&m_hwDeviceCtx);
  }
  m_hwDeviceType = AV_HWDEVICE_TYPE_NONE;
  m_hwPixFmtWanted = AV_PIX_FMT_NONE;
  m_hwNegotiatedActive = false;
  if (m_decodedFrame) {
    av_frame_unref(m_decodedFrame);
  }
  if (m_yuvFrame) {
    av_frame_unref(m_yuvFrame);
  }

  const AVCodec *softwareCodec = avcodec_find_decoder(codecId);
  if (!softwareCodec) {
    std::cerr << "Error: Software decoder not found during fallback."
              << std::endl;
    return false;
  }

  AVCodecContext *softwareCtx = avcodec_alloc_context3(softwareCodec);
  if (!softwareCtx) {
    std::cerr
        << "Error: Failed to allocate software codec context during fallback."
        << std::endl;
    return false;
  }

  if (avcodec_parameters_to_context(softwareCtx, m_codecParams) < 0) {
    avcodec_free_context(&softwareCtx);
    std::cerr << "Error: Failed to copy codec parameters during fallback."
              << std::endl;
    return false;
  }

  softwareCtx->thread_count = m_requestedThreadCount;
  softwareCtx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
  softwareCtx->pkt_timebase = m_timeBase;

  AVDictionary *fbOpts = nullptr;
  if (m_dav1dMaxFrameDelay >= 0 && softwareCodec->name &&
      std::strcmp(softwareCodec->name, "libdav1d") == 0) {
    av_dict_set(&fbOpts, "max_frame_delay",
                std::to_string(m_dav1dMaxFrameDelay).c_str(), 0);
  }

  if (avcodec_open2(softwareCtx, softwareCodec, fbOpts ? &fbOpts : nullptr) <
      0) {
    av_dict_free(&fbOpts);
    avcodec_free_context(&softwareCtx);
    std::cerr << "Error: Failed to open software decoder during fallback."
              << std::endl;
    return false;
  }
  av_dict_free(&fbOpts);

  m_codecCtx = softwareCtx;
  m_consecutiveEagainCount = 0;
  std::cout << "Successfully fell back to software decoder: "
            << softwareCodec->name << std::endl;
  return true;
}

std::string VideoDecoder::getPixelFormatName() const {
  if (m_allocatedFormat != AV_PIX_FMT_NONE) {
    const char *name = av_get_pix_fmt_name(m_allocatedFormat);
    if (name) {
      return std::string(name);
    }
  }
  return "unknown";
}

ColorPipelineInfo VideoDecoder::getColorInfo() const {
  ColorPipelineInfo info;

  AVColorSpace cs = AVCOL_SPC_UNSPECIFIED;
  AVColorPrimaries cp = AVCOL_PRI_UNSPECIFIED;
  AVColorTransferCharacteristic trc = AVCOL_TRC_UNSPECIFIED;
  AVColorRange cr = AVCOL_RANGE_UNSPECIFIED;
  AVPixelFormat pixFmt = AV_PIX_FMT_NONE;

  if (m_decodedFrame && m_decodedFrame->width > 0) {
    cs = m_decodedFrame->colorspace;
    cp = m_decodedFrame->color_primaries;
    trc = m_decodedFrame->color_trc;
    cr = m_decodedFrame->color_range;
    pixFmt = static_cast<AVPixelFormat>(m_decodedFrame->format);
  } else {
    if (m_codecCtx) {
      cs = m_codecCtx->colorspace;
      cp = m_codecCtx->color_primaries;
      trc = m_codecCtx->color_trc;
      cr = m_codecCtx->color_range;
      pixFmt = m_codecCtx->pix_fmt;
    } else if (m_codecParams) {
      cs = m_codecParams->color_space;
      cp = m_codecParams->color_primaries;
      trc = m_codecParams->color_trc;
      cr = m_codecParams->color_range;
      pixFmt = static_cast<AVPixelFormat>(m_codecParams->format);
    }
    if (m_hasLastFrameColorInfo) {
      if (m_lastFrameColorspace != AVCOL_SPC_UNSPECIFIED)
        cs = m_lastFrameColorspace;
      if (m_lastFrameColorPrimaries != AVCOL_PRI_UNSPECIFIED)
        cp = m_lastFrameColorPrimaries;
      if (m_lastFrameColorTrc != AVCOL_TRC_UNSPECIFIED)
        trc = m_lastFrameColorTrc;
      if (m_lastFrameColorRange != AVCOL_RANGE_UNSPECIFIED)
        cr = m_lastFrameColorRange;
      if (m_lastFramePixelFormat != AV_PIX_FMT_NONE)
        pixFmt = m_lastFramePixelFormat;
    }
  }

  if (m_allocatedFormat != AV_PIX_FMT_NONE) {
    pixFmt = m_allocatedFormat;
  }

  // 1. Color Space
  const char *csName = av_color_space_name(cs);
  info.colorSpace =
      (csName && cs != AVCOL_SPC_UNSPECIFIED) ? csName : "Unspecified";

  // 2. Color Primaries
  const char *cpName = av_color_primaries_name(cp);
  info.colorPrimaries =
      (cpName && cp != AVCOL_PRI_UNSPECIFIED) ? cpName : "Unspecified";

  // 3. Transfer Characteristic
  const char *trcName = av_color_transfer_name(trc);
  if (trcName && trc != AVCOL_TRC_UNSPECIFIED) {
    info.transferChar = trcName;
  } else {
    info.transferChar = "Unspecified";
  }

  // Friendly alias formatting for common TRCs
  if (trc == AVCOL_TRC_SMPTE2084) {
    info.transferChar = "PQ (ST 2084)";
  } else if (trc == AVCOL_TRC_ARIB_STD_B67) {
    info.transferChar = "HLG";
  } else if (trc == AVCOL_TRC_IEC61966_2_1) {
    info.transferChar = "sRGB";
  }

  // 4. Color Range
  if (cr == AVCOL_RANGE_MPEG) {
    info.colorRange = "Limited (16-235)";
  } else if (cr == AVCOL_RANGE_JPEG) {
    info.colorRange = "Full (0-255)";
  } else {
    info.colorRange = "Unspecified";
  }

  // 5. Pixel Format, Bit Depth & Chroma Subsampling
  if (pixFmt != AV_PIX_FMT_NONE) {
    const char *fmtName = av_get_pix_fmt_name(pixFmt);
    info.pixelFormat = fmtName ? fmtName : "Unknown";

    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(pixFmt);
    if (desc) {
      if (desc->nb_components > 0) {
        info.bitDepth = desc->comp[0].depth;
      }

      if (desc->flags & AV_PIX_FMT_FLAG_HWACCEL) {
        info.chromaSubsampling = "HW Surface";
      } else if (desc->nb_components == 1 || desc->nb_components == 2) {
        info.chromaSubsampling = "4:0:0 (Mono)";
      } else if (desc->log2_chroma_w == 0 && desc->log2_chroma_h == 0) {
        info.chromaSubsampling = "4:4:4";
      } else if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 0) {
        info.chromaSubsampling = "4:2:2";
      } else if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 1) {
        info.chromaSubsampling = "4:2:0";
      } else if (desc->log2_chroma_w == 2 && desc->log2_chroma_h == 0) {
        info.chromaSubsampling = "4:1:1";
      }
    }
  }

  // 6. HDR Metadata Inspection
  info.isHDR = false;
  info.hdrType = "SDR";

  if (trc == AVCOL_TRC_SMPTE2084) {
    info.isHDR = true;
    info.hdrType = "HDR10 (PQ)";
  } else if (trc == AVCOL_TRC_ARIB_STD_B67) {
    info.isHDR = true;
    info.hdrType = "HLG";
  }

  if (m_decodedFrame && m_decodedFrame->width > 0) {
    for (int i = 0; i < m_decodedFrame->nb_side_data; i++) {
      const AVFrameSideData *sd = m_decodedFrame->side_data[i];
      if (!sd)
        continue;
      // The dynamic-metadata types below only exist on newer FFmpeg; on
      // an older one such a stream still decodes and tone maps, it just
      // reports as plain HDR10 rather than by name.
#if NAIKAV_HAVE_HDR10PLUS
      if (sd->type == AV_FRAME_DATA_DYNAMIC_HDR_PLUS) {
        info.isHDR = true;
        info.hdrType = "HDR10+";
      } else
#endif
#if NAIKAV_HAVE_DOVI_METADATA
          if (sd->type == AV_FRAME_DATA_DOVI_METADATA) {
        info.isHDR = true;
        info.hdrType = "Dolby Vision";
      } else
#endif
          if (sd->type == AV_FRAME_DATA_MASTERING_DISPLAY_METADATA &&
              !info.isHDR) {
        info.isHDR = true;
        info.hdrType = "HDR10";
      }
    }
  } else if (m_hasLastFrameColorInfo) {
    if (m_lastFrameHasDovi) {
      info.isHDR = true;
      info.hdrType = "Dolby Vision";
    } else if (m_lastFrameHasHdrPlus) {
      info.isHDR = true;
      info.hdrType = "HDR10+";
    } else if (m_lastFrameHasMasteringMetadata && !info.isHDR) {
      info.isHDR = true;
      info.hdrType = "HDR10";
    }
  }

  // 7. What the pipeline actually did with it. Reporting the source's HDR
  //    standard without this says nothing about whether the picture on
  //    screen was converted for an SDR display or just truncated.
  info.toneMapped = m_lastFrameToneMapped;
  info.colorAdjusted = m_lastFrameColorAdjusted;
  if (m_lastFrameToneMapped && m_toneMapper.isReady()) {
    info.toneMapSourceNits = m_toneMapper.sourcePeakNits();
    info.toneMapTargetNits = m_toneMapper.targetPeakNits();
    info.toneMapDynamic = (m_lastFrameDynamicPeak > 0.0f);
    info.toneMapDynamicNits = m_lastFrameDynamicPeak;
  }

  return info;
}
