// Sound and pictures between WebKit and memrium-web-rtc, which carries Opus and VP8 frames: GStreamer makes them from
// what a track says, and turns the other side's back into what a track can play.
#pragma once

#if ENABLE(WEB_RTC)

#include "GRefPtrGStreamer.h"
#include "MediaStreamTrackPrivate.h"
#include "RealtimeMediaSource.h"
#include "RealtimeMediaSourceSettings.h"
#include <atomic>
#include <wtf/Function.h>

namespace WebCore {

// A track of the page's, encoded. One of the two below, by its kind.
class Str0mOutgoing : public ThreadSafeRefCounted<Str0mOutgoing, WTF::DestructionThread::Main> {
public:
    // called on GStreamer's thread: a frame and its time (48 kHz for sound, 90 kHz for pictures)
    using Sink = Function<void(uint64_t, std::span<const uint8_t>)>;
    virtual ~Str0mOutgoing() = default;

    virtual void setTrack(RefPtr<MediaStreamTrackPrivate>&&) = 0;
    // no frames after it returns
    virtual void stop() = 0;
    // pictures: the next one has to stand on its own
    virtual void keyframe() { }
};

class Str0mOutgoingAudio final : public Str0mOutgoing
    , private MediaStreamTrackPrivateObserver
    , private RealtimeMediaSource::AudioSampleObserver
    , private CanMakeThreadSafeCheckedPtr<Str0mOutgoingAudio> {
    WTF_MAKE_TZONE_ALLOCATED(Str0mOutgoingAudio);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Str0mOutgoingAudio);
public:
    static Ref<Str0mOutgoingAudio> create(Sink&& sink) { return adoptRef(*new Str0mOutgoingAudio(WTF::move(sink))); }
    ~Str0mOutgoingAudio() { stop(); }

    void setTrack(RefPtr<MediaStreamTrackPrivate>&&) final;
    void stop() final;

    void ref() const final { Str0mOutgoing::ref(); }
    void deref() const final { Str0mOutgoing::deref(); }

private:
    explicit Str0mOutgoingAudio(Sink&&);

    uint32_t checkedPtrCount() const final { return CanMakeThreadSafeCheckedPtr::checkedPtrCount(); }
    uint32_t checkedPtrCountWithoutThreadCheck() const final { return CanMakeThreadSafeCheckedPtr::checkedPtrCountWithoutThreadCheck(); }
    void incrementCheckedPtrCount() const final { CanMakeThreadSafeCheckedPtr::incrementCheckedPtrCount(); }
    void decrementCheckedPtrCount() const final { CanMakeThreadSafeCheckedPtr::decrementCheckedPtrCount(); }
    void setDidBeginCheckedPtrDeletion() final { CanMakeThreadSafeCheckedPtr::setDidBeginCheckedPtrDeletion(); }

    void audioSamplesAvailable(const WTF::MediaTime&, const PlatformAudioData&, const AudioStreamDescription&, size_t) final;
    void trackEnded(MediaStreamTrackPrivate&) final { m_silent = true; }
    void trackMutedChanged(MediaStreamTrackPrivate& track) final { silence(track); }
    void trackSettingsChanged(MediaStreamTrackPrivate&) final { }
    void trackEnabledChanged(MediaStreamTrackPrivate& track) final { silence(track); }
    // a muted or disabled track sends nothing
    void silence(MediaStreamTrackPrivate& track) { m_silent = track.muted() || !track.enabled() || track.ended(); }

    Sink m_sink;
    RefPtr<MediaStreamTrackPrivate> m_track;
    GRefPtr<GstElement> m_pipeline;
    GRefPtr<GstElement> m_source;
    std::atomic<bool> m_silent { true };
    uint64_t m_time { 0 };
};

// the other side's track, decoded
class Str0mIncomingAudio final : public RealtimeMediaSource, public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<Str0mIncomingAudio, WTF::DestructionThread::Main> {
    WTF_MAKE_TZONE_ALLOCATED(Str0mIncomingAudio);
public:
    WTF_ABSTRACT_THREAD_SAFE_REF_COUNTED_AND_CAN_MAKE_WEAK_PTR_IMPL;

    static Ref<Str0mIncomingAudio> create(String&& trackId) { return adoptRef(*new Str0mIncomingAudio(WTF::move(trackId))); }
    ~Str0mIncomingAudio();

    // one Opus frame
    void push(std::span<const uint8_t>);
    void end();

private:
    explicit Str0mIncomingAudio(String&&);

    const RealtimeMediaSourceCapabilities& capabilities() final;
    const RealtimeMediaSourceSettings& settings() final { return m_settings; }

    RealtimeMediaSourceSettings m_settings;
    GRefPtr<GstElement> m_pipeline;
    GRefPtr<GstElement> m_source;
};

class Str0mOutgoingVideo final : public Str0mOutgoing
    , private MediaStreamTrackPrivateObserver
    , private RealtimeMediaSource::VideoFrameObserver
    , private CanMakeThreadSafeCheckedPtr<Str0mOutgoingVideo> {
    WTF_MAKE_TZONE_ALLOCATED(Str0mOutgoingVideo);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Str0mOutgoingVideo);
public:
    static Ref<Str0mOutgoingVideo> create(Sink&& sink) { return adoptRef(*new Str0mOutgoingVideo(WTF::move(sink))); }
    ~Str0mOutgoingVideo() { stop(); }

    void setTrack(RefPtr<MediaStreamTrackPrivate>&&) final;
    void stop() final;
    void keyframe() final;

    void ref() const final { Str0mOutgoing::ref(); }
    void deref() const final { Str0mOutgoing::deref(); }

private:
    explicit Str0mOutgoingVideo(Sink&&);


    void videoFrameAvailable(VideoFrame&, VideoFrameTimeMetadata) final;
    void trackEnded(MediaStreamTrackPrivate&) final { m_silent = true; }
    void trackMutedChanged(MediaStreamTrackPrivate& track) final { silence(track); }
    void trackSettingsChanged(MediaStreamTrackPrivate&) final { }
    void trackEnabledChanged(MediaStreamTrackPrivate& track) final { silence(track); }
    void silence(MediaStreamTrackPrivate& track) { m_silent = track.muted() || !track.enabled() || track.ended(); }

    Sink m_sink;
    RefPtr<MediaStreamTrackPrivate> m_track;
    GRefPtr<GstElement> m_pipeline;
    GRefPtr<GstElement> m_source;
    GRefPtr<GstElement> m_output;
    std::atomic<bool> m_silent { true };
};

// the other side's pictures, decoded
class Str0mIncomingVideo final : public RealtimeMediaSource, public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<Str0mIncomingVideo, WTF::DestructionThread::Main> {
    WTF_MAKE_TZONE_ALLOCATED(Str0mIncomingVideo);
public:
    WTF_ABSTRACT_THREAD_SAFE_REF_COUNTED_AND_CAN_MAKE_WEAK_PTR_IMPL;

    static Ref<Str0mIncomingVideo> create(String&& trackId) { return adoptRef(*new Str0mIncomingVideo(WTF::move(trackId))); }
    ~Str0mIncomingVideo();

    // one VP8 frame
    void push(std::span<const uint8_t>);
    void end();

private:
    explicit Str0mIncomingVideo(String&&);

    const RealtimeMediaSourceCapabilities& capabilities() final;
    const RealtimeMediaSourceSettings& settings() final { return m_settings; }

    RealtimeMediaSourceSettings m_settings;
    GRefPtr<GstElement> m_pipeline;
    GRefPtr<GstElement> m_source;
    IntSize m_size;
};

} // namespace WebCore

#endif // ENABLE(WEB_RTC)
