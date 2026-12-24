#pragma once
#include "core/MetricRing.hpp"
#include <atomic>

struct PipelineMetrics {
    alignas(64) std::atomic<bool> m_profilingEnabled{false};

    void setProfilingEnabled(bool enabled) {
        m_profilingEnabled.store(enabled, std::memory_order_relaxed);
    }

    // Queue depths (M1, M2, M3, M3b)
    alignas(64) std::atomic<int> m_videoPacketQueueDepth{0};
    alignas(64) std::atomic<int> m_audioPacketQueueDepth{0};
    alignas(64) std::atomic<int> m_subtitlePacketQueueDepth{0};
    alignas(64) std::atomic<int> m_decodedFrameQueueDepth{0};

    // Rings (M4, M5, M6, M7, M9, V5 extended)
    MetricRing<256> m_demuxTimePerPacketUs;
    MetricRing<256> m_decodeSubmitTimeUs;
    MetricRing<256> m_decodeTimePerFrameUs;
    MetricRing<256> m_frameQueueWaitUs;
    MetricRing<256> m_convertTimeUs;
    MetricRing<256> m_uploadTimeUs;
    MetricRing<256> m_avClockOffsetMs;
    MetricRing<256> m_seekLatencyMs;

    // Counter (M8) + mutually exclusive V6 frame-disposition accounting
    alignas(64) std::atomic<uint64_t> m_nextFrameId{1};
    alignas(64) std::atomic<uint64_t> m_framesDecodedCount{0};
    alignas(64) std::atomic<uint64_t> m_framesPresentedCount{0};
    alignas(64) std::atomic<uint64_t> m_framesDroppedCount{0};
    alignas(64) std::atomic<uint64_t> m_dropReasonLateDecode{0};
    alignas(64) std::atomic<uint64_t> m_dropReasonRenderSupersede{0};
    alignas(64) std::atomic<uint64_t> m_dropReasonQueueOverflow{0};
    alignas(64) std::atomic<uint64_t> m_dropReasonConvertFail{0};
    alignas(64) std::atomic<uint64_t> m_dropReasonStaleSeek{0};
    alignas(64) std::atomic<uint64_t> m_discardedCatchupCount{0};
    alignas(64) std::atomic<uint64_t> m_discardedSeekCount{0};
    alignas(64) std::atomic<uint64_t> m_discardedShutdownCount{0};

    void recordDemuxTime(float us) {
        if (m_profilingEnabled.load(std::memory_order_relaxed)) {
            m_demuxTimePerPacketUs.record(us);
        }
    }

    void recordDecodeSubmitTime(float us) {
        if (m_profilingEnabled.load(std::memory_order_relaxed)) {
            m_decodeSubmitTimeUs.record(us);
        }
    }

    void recordDecodeTime(float us) {
        if (m_profilingEnabled.load(std::memory_order_relaxed)) {
            m_decodeTimePerFrameUs.record(us);
        }
    }

    void recordFrameQueueWait(float us) {
        if (m_profilingEnabled.load(std::memory_order_relaxed)) {
            m_frameQueueWaitUs.record(us);
        }
    }

    void recordConvertTime(float us) {
        if (m_profilingEnabled.load(std::memory_order_relaxed)) {
            m_convertTimeUs.record(us);
        }
    }

    void recordUploadTime(float us) {
        if (m_profilingEnabled.load(std::memory_order_relaxed)) {
            m_uploadTimeUs.record(us);
        }
    }

    void recordClockOffset(float ms) {
        if (m_profilingEnabled.load(std::memory_order_relaxed)) {
            m_avClockOffsetMs.record(ms);
        }
    }

    void recordSeekLatency(float ms) {
        if (m_profilingEnabled.load(std::memory_order_relaxed)) {
            m_seekLatencyMs.record(ms);
        }
    }

    void incrementFramesDropped() {
        m_framesDroppedCount.fetch_add(1, std::memory_order_relaxed);
    }
};
