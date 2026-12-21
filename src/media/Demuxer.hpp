#pragma once

#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include "core/ThreadSafeQueue.hpp"
#include "core/MetricRing.hpp"
#include "subtitle/SubtitleTrack.hpp"
#include "audio/AudioTrack.hpp"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mastering_display_metadata.h>
}

// Coordinates the seek catch-up phase between PlayerController and the
// Demuxer. LANDING: the player repositions immediately and decodes up to the
// target silently - only the target frame is shown. While it is active the
// demuxer drops pre-target audio.
enum class SeekCatchupMode { NONE = 0, LANDING };

class Demuxer {
private:
    std::string m_filename;
    std::string m_lastError;
    double m_videoFrameRate = 0.0;
    float m_probedMasteringNits = 0.0f;
    float m_probedContentLightNits = 0.0f;
    void probeHdrMetadata();
    AVFormatContext* m_formatCtx;
    
    std::atomic<int> m_videoStreamIdx;
    std::atomic<int> m_audioStreamIdx;
    std::atomic<int> m_subtitleStreamIdx{-1};
    std::vector<naikav::subtitle::SubtitleTrackInfo> m_subtitleTracks;
    std::vector<naikav::audio::AudioTrackInfo> m_audioTracks;
    
    AVCodecParameters* m_videoCodecParams;
    AVCodecParameters* m_audioCodecParams;
    
    AVRational m_videoTimeBase;
    AVRational m_audioTimeBase;

    // The instant the *file* begins, in AV_TIME_BASE units, and the same
    // instant expressed in each stream's own time base.
    //
    // Every stream timestamp is normalised against this one shared origin,
    // never against the stream's own start_time. Those differ: this
    // project's 4K HDR10+ test clip starts its video stream at 0.838s and
    // its audio stream at 0.000s, so subtracting each stream's own start
    // shifted video 838ms earlier than audio -- audible as the audio
    // lagging by most of a second. A common origin preserves the relative
    // offset the container describes while still letting the timeline
    // start at zero for a file that begins at some large timestamp (an
    // MPEG-TS recording, say).
    int64_t m_startTimeUs;
    int64_t m_videoStartTime;
    int64_t m_audioStartTime;
    void computeStartTimes();
    
    double m_duration; // in seconds
    
    ThreadSafeQueue<AVPacket*>& m_videoQueue;
    ThreadSafeQueue<AVPacket*>& m_audioQueue;
    ThreadSafeQueue<AVPacket*>* m_subtitleQueue = nullptr;
    
    std::thread m_thread;
    std::atomic<bool> m_running;
    std::atomic<bool> m_seekRequested;
    std::atomic<double> m_seekTargetTime;
    std::mutex m_seekMutex;
    mutable std::mutex m_audioStreamMutex;
    std::atomic<bool> m_eof;

    // Seek catch-up coordination: while active, audio packets from before
    // the target are dropped.
    std::atomic<SeekCatchupMode> m_catchupMode;
    std::atomic<double> m_catchupTarget;
    MetricRing<256>& m_demuxTimeRing;
    std::atomic<bool>& m_profilingEnabled;

    // Bumped once per completed seek (in performSeek(), after repositioning
    // the format context but before any further packets are read). Every
    // packet pushed afterward is tagged with this generation via its
    // opaque field (see threadLoop()). Consumers (VideoDecoder/AudioDecoder,
    // via attachSeekGeneration()) compare a packet's tag against this
    // counter's *current* live value at the moment they pop it, and drop
    // the packet if it doesn't match -- catching staleness by where the
    // packet's data actually came from, not by when the consumer thread's
    // loop iteration happened to start.
    std::atomic<uint64_t> m_seekGeneration{0};

    // Set once the AudioDecoder exists (see attachAudioPausedFlag). Lets the
    // read loop tell whether the audio packet queue currently has a consumer
    // draining it, so it never blocks pushing to a queue nothing is popping.
    std::atomic<std::atomic<bool>*> m_audioPausedFlag{nullptr};
    bool m_audioOnly = false;
    std::atomic<bool> m_audioMuted{false};

    void threadLoop();
    void performSeek();
    double packetTimeSeconds(const AVPacket* pkt, int streamIdx) const;

public:
    Demuxer(const std::string& filename, 
            ThreadSafeQueue<AVPacket*>& videoQueue, 
            ThreadSafeQueue<AVPacket*>& audioQueue,
            MetricRing<256>& demuxTimeRing,
            std::atomic<bool>& profilingEnabled);
    Demuxer(const std::string& filename, 
            ThreadSafeQueue<AVPacket*>& videoQueue, 
            ThreadSafeQueue<AVPacket*>& audioQueue);
    ~Demuxer();

    bool open();

    // Why the last open() returned false, in a form fit to show a user.
    // Empty when open() succeeded. Demuxer::open() reports its failures on
    // stderr, which the MSVC build has no console for -- without this a bad
    // file leaves the welcome screen up with no explanation at all.
    const std::string& getLastError() const { return m_lastError; }
    void start();
    void stop();
    
    // Seek to a timestamp in seconds
    void seek(double timeInSeconds);

    // Enter/leave seek catch-up mode (see SeekCatchupMode)
    void setCatchup(SeekCatchupMode mode, double targetSeconds);

    void setAudioOnly(bool audioOnly) { m_audioOnly = audioOnly; }
    void setAudioMuted(bool muted) { m_audioMuted.store(muted, std::memory_order_relaxed); }

    // Give the demuxer a live view of AudioDecoder's paused flag. Must be
    // called before start(), since the read loop is not synchronized with
    // this pointer assignment.
    void attachAudioPausedFlag(std::atomic<bool>* flag) { m_audioPausedFlag.store(flag, std::memory_order_relaxed); }

    // Attach subtitle packet queue for embedded subtitle demuxing
    void attachSubtitleQueue(ThreadSafeQueue<AVPacket*>* queue) { m_subtitleQueue = queue; }

    // Live pointer to the seek-generation counter, for VideoDecoder/
    // AudioDecoder to compare a popped packet's tag against (see
    // attachSeekGeneration() on those classes).
    std::atomic<uint64_t>* seekGenerationPtr() { return &m_seekGeneration; }

    // Audio stream selection & track querying
    const std::vector<naikav::audio::AudioTrackInfo>& getAudioTracks() const { return m_audioTracks; }
    bool selectAudioStream(int streamIdx);

    // Getters
    int getVideoStreamIndex() const { return m_videoStreamIdx; }
    int getAudioStreamIndex() const { return m_audioStreamIdx.load(); }
    int getSubtitleStreamIndex() const { return m_subtitleStreamIdx.load(); }
    void setSubtitleStreamIndex(int idx) { m_subtitleStreamIdx.store(idx); }
    const std::vector<naikav::subtitle::SubtitleTrackInfo>& getSubtitleTracks() const { return m_subtitleTracks; }

    AVCodecParameters* getVideoCodecParams() const { return m_videoCodecParams; }
    AVCodecParameters* getAudioCodecParams() const {
        std::lock_guard<std::mutex> lock(m_audioStreamMutex);
        return m_audioCodecParams;
    }
    AVCodecParameters* getAudioCodecParams(int streamIdx) const;
    AVRational getAudioTimeBase(int streamIdx) const;
    int64_t getAudioStartTime(int streamIdx) const;

    AVCodecParameters* getSubtitleCodecParams(int streamIdx) const;
    AVRational getSubtitleTimeBase(int streamIdx) const;
    int64_t getSubtitleStartTime(int streamIdx) const;

    AVRational getVideoTimeBase() const { return m_videoTimeBase; }

    // Frames per second of the video stream, or 0 when the container
    // declares no usable rate. AVCodecParameters::framerate is frequently
    // left unset by demuxers, so this comes off the stream itself.
    double getVideoFrameRate() const { return m_videoFrameRate; }

    // Static HDR metadata recovered from the video bitstream, in nits, or
    // 0 when the stream carries none. Some containers (Matroska in
    // particular) keep no stream-level copy, so the only place these
    // exist is the codec's own SEI -- which a *hardware* decoder does not
    // expose. Probed once at open(); see probeHdrMetadata().
    float getProbedMasteringPeakNits() const { return m_probedMasteringNits; }
    float getProbedContentLightNits() const { return m_probedContentLightNits; }

    // Scans a single HEVC packet (HVCC length-prefixed when hvccNalLenSize
    // is in [1..4], or Annex-B start codes otherwise) for HDR10 PREFIX_SEI
    // payloads (137 Mastering Display, 144 Content Light Level). Returns true if
    // either luminance metric was found.
    static bool extractHevcHdrSeiFromPacket(const uint8_t* data, size_t size,
                                            int hvccNalLenSize,
                                            float& outMasteringNits,
                                            float& outContentLightNits);
    AVRational getAudioTimeBase() const {
        std::lock_guard<std::mutex> lock(m_audioStreamMutex);
        return m_audioTimeBase;
    }
    int64_t getVideoStartTime() const { return m_videoStartTime; }
    int64_t getAudioStartTime() const {
        std::lock_guard<std::mutex> lock(m_audioStreamMutex);
        return m_audioStartTime;
    }
    double getDuration() const { return m_duration; }
    bool isEOF() const { return m_eof.load(); }
    bool isSeekRequested() const { return m_seekRequested.load(); }

    // Container-level metadata tags (e.g. artist/genre/ReplayGain), for
    // callers that want to read them directly (see
    // naikav::dsp::readTaggedLoudnessAsLufs() and getGenreTag() below).
    // nullptr if no format is open.
    AVDictionary* getFormatMetadata() const { return m_formatCtx ? m_formatCtx->metadata : nullptr; }

    // Per-stream metadata tags for the audio stream specifically -- some
    // containers (e.g. FLAC with per-stream Vorbis comments) attach tags
    // there rather than at the format level. nullptr if there's no audio
    // stream open.
    AVDictionary* getAudioStreamMetadata() const {
        int idx = m_audioStreamIdx.load();
        if (!m_formatCtx || idx < 0 || idx >= static_cast<int>(m_formatCtx->nb_streams)) {
            return nullptr;
        }
        return m_formatCtx->streams[idx]->metadata;
    }

    // Convenience accessor for the free-form genre tag (container "genre"
    // key, which FFmpeg normalizes ID3 TCON/Vorbis comment "GENRE"/etc.
    // into), for naikav::dsp::presetForGenreTag(). Empty string if absent.
    std::string getGenreTag() const {
        if (const AVDictionary* d = getFormatMetadata()) {
            if (const AVDictionaryEntry* e = av_dict_get(d, "genre", nullptr, 0)) {
                return e->value;
            }
        }
        if (const AVDictionary* d = getAudioStreamMetadata()) {
            if (const AVDictionaryEntry* e = av_dict_get(d, "genre", nullptr, 0)) {
                return e->value;
            }
        }
        return "";
    }
};


