#include "config.h"
#include "Str0mAudio.h"

#if ENABLE(WEB_RTC)

#include "GStreamerAudioData.h"
#include "GStreamerAudioStreamDescription.h"
#include "GStreamerCommon.h"
#include "RealtimeMediaSourceCapabilities.h"
#include "VideoFrameGStreamer.h"
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>
#include <wtf/MainThread.h>
#include <wtf/MediaTime.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(Str0mOutgoingAudio);
WTF_MAKE_TZONE_ALLOCATED_IMPL(Str0mIncomingAudio);
WTF_MAKE_TZONE_ALLOCATED_IMPL(Str0mOutgoingVideo);
WTF_MAKE_TZONE_ALLOCATED_IMPL(Str0mIncomingVideo);

// appsrc name=in ! ... ! appsink name=out, playing; `heard` is called on GStreamer's thread
static GRefPtr<GstElement> startPipeline(const char* description, GRefPtr<GstElement>& source, GstAppSinkCallbacks& heard, void* user)
{
    ensureGStreamerInitialized();
    GRefPtr<GstElement> pipeline = gst_parse_launch(description, nullptr);
    if (!pipeline) {
        WTFLogAlways("memrium-rtc: no pipeline: %s", description);
        return nullptr;
    }
    source = adoptGRef(gst_bin_get_by_name(GST_BIN(pipeline.get()), "in"));
    auto sink = adoptGRef(gst_bin_get_by_name(GST_BIN(pipeline.get()), "out"));
    gst_app_sink_set_callbacks(GST_APP_SINK(sink.get()), &heard, user, nullptr);
    gst_element_set_state(pipeline.get(), GST_STATE_PLAYING);
    return pipeline;
}

Str0mOutgoingAudio::Str0mOutgoingAudio(Sink&& sink)
    : m_sink(WTF::move(sink))
{
    static GstAppSinkCallbacks callbacks = { nullptr, nullptr, [](GstAppSink* appsink, gpointer user) -> GstFlowReturn {
        auto& self = *static_cast<Str0mOutgoingAudio*>(user);
        auto sample = adoptGRef(gst_app_sink_pull_sample(appsink));
        if (!sample)
            return GST_FLOW_EOS;
        GstMapInfo map;
        auto* buffer = gst_sample_get_buffer(sample.get());
        if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
            return GST_FLOW_OK;
        if (!self.m_silent)
            self.m_sink(self.m_time, unsafeMakeSpan(map.data, map.size));
        // (frames of 20 ms)
        self.m_time += 960;
        gst_buffer_unmap(buffer, &map);
        return GST_FLOW_OK;
    }, nullptr, nullptr, { nullptr } };
    m_pipeline = startPipeline("appsrc name=in is-live=true format=time do-timestamp=true ! audioconvert ! audioresample"
        " ! audio/x-raw,rate=48000,channels=2 ! opusenc audio-type=voice frame-size=20 ! appsink name=out sync=false", m_source, callbacks, this);
}

void Str0mOutgoingAudio::setTrack(RefPtr<MediaStreamTrackPrivate>&& track)
{
    if (RefPtr old = std::exchange(m_track, nullptr)) {
        old->source().removeAudioSampleObserver(*this);
        old->removeObserver(*this);
    }
    m_silent = true;
    if (!track || !m_pipeline)
        return;
    m_track = WTF::move(track);
    silence(*m_track);
    m_track->addObserver(*this);
    m_track->source().addAudioSampleObserver(*this);
}

void Str0mOutgoingAudio::stop()
{
    setTrack(nullptr);
    if (auto pipeline = std::exchange(m_pipeline, nullptr))
        gst_element_set_state(pipeline.get(), GST_STATE_NULL);
}

void Str0mOutgoingAudio::audioSamplesAvailable(const WTF::MediaTime&, const PlatformAudioData& data, const AudioStreamDescription&, size_t)
{
    if (m_silent)
        return;
    // the sample itself is not ours to restamp: its buffer is copied (the memory in it is shared)
    auto& sample = downcast<GStreamerAudioData>(data).getSample();
    auto buffer = adoptGRef(gst_buffer_copy(gst_sample_get_buffer(sample.get())));
    GST_BUFFER_PTS(buffer.get()) = GST_CLOCK_TIME_NONE;
    GST_BUFFER_DTS(buffer.get()) = GST_CLOCK_TIME_NONE;
    auto copy = adoptGRef(gst_sample_new(buffer.get(), gst_sample_get_caps(sample.get()), nullptr, nullptr));
    gst_app_src_push_sample(GST_APP_SRC(m_source.get()), copy.get());
}

Str0mIncomingAudio::Str0mIncomingAudio(String&& trackId)
    : RealtimeMediaSource(CaptureDevice { WTF::move(trackId), CaptureDevice::DeviceType::Microphone, "remote audio"_s })
{
    static GstAppSinkCallbacks callbacks = { nullptr, nullptr, [](GstAppSink* appsink, gpointer user) -> GstFlowReturn {
        auto& self = *static_cast<Str0mIncomingAudio*>(user);
        auto sample = adoptGRef(gst_app_sink_pull_sample(appsink));
        if (!sample)
            return GST_FLOW_EOS;
        auto* buffer = gst_sample_get_buffer(sample.get());
        auto time = MediaTime(GST_TIME_AS_USECONDS(GST_BUFFER_PTS(buffer)), G_USEC_PER_SEC);
        auto bytes = gst_buffer_get_size(buffer);
        // WebKit's player keeps the times of what is not a capture, and these count from this pipeline's start: it
        // would take them for long past and play nothing. Without times it plays one after the other, as they come.
        auto untimed = adoptGRef(gst_buffer_copy(buffer));
        GST_BUFFER_PTS(untimed.get()) = GST_CLOCK_TIME_NONE;
        GST_BUFFER_DTS(untimed.get()) = GST_CLOCK_TIME_NONE;
        sample = adoptGRef(gst_sample_new(untimed.get(), gst_sample_get_caps(sample.get()), nullptr, nullptr));
        GStreamerAudioData frames(WTF::move(sample));
        GStreamerAudioStreamDescription description(frames.getAudioInfo());
        self.audioSamplesAvailable(time, frames, description, bytes / description.getInfo().bpf);
        return GST_FLOW_OK;
    }, nullptr, nullptr, { nullptr } };
    m_pipeline = startPipeline("appsrc name=in is-live=true format=time do-timestamp=true caps=audio/x-opus,channel-mapping-family=0"
        " ! opusdec ! audioconvert ! audio/x-raw,format=F32LE,layout=interleaved,rate=48000,channels=2 ! appsink name=out sync=false", m_source, callbacks, this);
}

Str0mIncomingAudio::~Str0mIncomingAudio()
{
    end();
}

void Str0mIncomingAudio::push(std::span<const uint8_t> frame)
{
    if (!m_pipeline)
        return;
    if (muted())
        setMuted(false);
    auto* buffer = gst_buffer_new_memdup(frame.data(), frame.size());
    gst_app_src_push_buffer(GST_APP_SRC(m_source.get()), buffer);
}

void Str0mIncomingAudio::end()
{
    if (auto pipeline = std::exchange(m_pipeline, nullptr))
        gst_element_set_state(pipeline.get(), GST_STATE_NULL);
}

const RealtimeMediaSourceCapabilities& Str0mIncomingAudio::capabilities()
{
    return RealtimeMediaSourceCapabilities::emptyCapabilities();
}

Str0mOutgoingVideo::Str0mOutgoingVideo(Sink&& sink)
    : m_sink(WTF::move(sink))
{
    static GstAppSinkCallbacks callbacks = { nullptr, nullptr, [](GstAppSink* appsink, gpointer user) -> GstFlowReturn {
        auto& self = *static_cast<Str0mOutgoingVideo*>(user);
        auto sample = adoptGRef(gst_app_sink_pull_sample(appsink));
        if (!sample)
            return GST_FLOW_EOS;
        GstMapInfo map;
        auto* buffer = gst_sample_get_buffer(sample.get());
        if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
            return GST_FLOW_OK;
        if (!self.m_silent)
            self.m_sink(gst_util_uint64_scale(GST_BUFFER_PTS(buffer), 90000, GST_SECOND), unsafeMakeSpan(map.data, map.size));
        gst_buffer_unmap(buffer, &map);
        return GST_FLOW_OK;
    }, nullptr, nullptr, { nullptr } };
    // (a fixed rate: nothing estimates what the network takes yet. Frames the encoder cannot keep up with are dropped.)
    m_pipeline = startPipeline("appsrc name=in is-live=true format=time do-timestamp=true ! queue max-size-buffers=2 leaky=downstream"
        " ! videoconvert ! video/x-raw,format=I420 ! vp8enc deadline=1 cpu-used=8 threads=4 end-usage=cbr target-bitrate=1500000"
        " keyframe-max-dist=3000 lag-in-frames=0 error-resilient=partitions ! appsink name=out sync=false", m_source, callbacks, this);
    if (m_pipeline)
        m_output = adoptGRef(gst_bin_get_by_name(GST_BIN(m_pipeline.get()), "out"));
}

void Str0mOutgoingVideo::setTrack(RefPtr<MediaStreamTrackPrivate>&& track)
{
    if (RefPtr old = std::exchange(m_track, nullptr)) {
        old->source().removeVideoFrameObserver(*this);
        old->removeObserver(*this);
    }
    m_silent = true;
    if (!track || !m_pipeline)
        return;
    m_track = WTF::move(track);
    silence(*m_track);
    m_track->addObserver(*this);
    m_track->source().addVideoFrameObserver(*this);
}

void Str0mOutgoingVideo::stop()
{
    setTrack(nullptr);
    m_output = nullptr;
    if (auto pipeline = std::exchange(m_pipeline, nullptr))
        gst_element_set_state(pipeline.get(), GST_STATE_NULL);
}

void Str0mOutgoingVideo::keyframe()
{
    if (m_output)
        gst_element_send_event(m_output.get(), gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 0));
}

void Str0mOutgoingVideo::videoFrameAvailable(VideoFrame& frame, VideoFrameTimeMetadata)
{
    if (m_silent)
        return;
    // (the frame may live on the graphics card)
    auto sample = downcast<VideoFrameGStreamer>(frame).downloadSample();
    if (!sample)
        return;
    auto buffer = adoptGRef(gst_buffer_copy(gst_sample_get_buffer(sample.get())));
    GST_BUFFER_PTS(buffer.get()) = GST_CLOCK_TIME_NONE;
    GST_BUFFER_DTS(buffer.get()) = GST_CLOCK_TIME_NONE;
    auto copy = adoptGRef(gst_sample_new(buffer.get(), gst_sample_get_caps(sample.get()), nullptr, nullptr));
    gst_app_src_push_sample(GST_APP_SRC(m_source.get()), copy.get());
}

Str0mIncomingVideo::Str0mIncomingVideo(String&& trackId)
    : RealtimeMediaSource(CaptureDevice { WTF::move(trackId), CaptureDevice::DeviceType::Camera, "remote video"_s })
{
    static GstAppSinkCallbacks callbacks = { nullptr, nullptr, [](GstAppSink* appsink, gpointer user) -> GstFlowReturn {
        auto& self = *static_cast<Str0mIncomingVideo*>(user);
        auto sample = adoptGRef(gst_app_sink_pull_sample(appsink));
        if (!sample)
            return GST_FLOW_EOS;
        GstVideoInfo info;
        if (!gst_video_info_from_caps(&info, gst_sample_get_caps(sample.get())))
            return GST_FLOW_OK;
        IntSize size(GST_VIDEO_INFO_WIDTH(&info), GST_VIDEO_INFO_HEIGHT(&info));
        if (size != self.m_size) {
            self.m_size = size;
            callOnMainThread([source = Ref { self }, size] { source->setSize(size); });
        }
        VideoFrameGStreamer::CreateOptions options(IntSize { size });
        options.presentationTime = MediaTime(GST_TIME_AS_USECONDS(GST_BUFFER_PTS(gst_sample_get_buffer(sample.get()))), G_USEC_PER_SEC);
        options.contentHint = VideoFrameContentHint::WebRTC;
        self.videoFrameAvailable(VideoFrameGStreamer::create(WTF::move(sample), options), { });
        return GST_FLOW_OK;
    }, nullptr, nullptr, { nullptr } };
    m_pipeline = startPipeline("appsrc name=in is-live=true format=time do-timestamp=true caps=video/x-vp8"
        " ! vp8dec ! videoconvert ! video/x-raw,format=I420 ! appsink name=out sync=false", m_source, callbacks, this);
}

Str0mIncomingVideo::~Str0mIncomingVideo()
{
    end();
}

void Str0mIncomingVideo::push(std::span<const uint8_t> frame)
{
    if (!m_pipeline)
        return;
    if (muted())
        setMuted(false);
    gst_app_src_push_buffer(GST_APP_SRC(m_source.get()), gst_buffer_new_memdup(frame.data(), frame.size()));
}

void Str0mIncomingVideo::end()
{
    if (auto pipeline = std::exchange(m_pipeline, nullptr))
        gst_element_set_state(pipeline.get(), GST_STATE_NULL);
}

const RealtimeMediaSourceCapabilities& Str0mIncomingVideo::capabilities()
{
    return RealtimeMediaSourceCapabilities::emptyCapabilities();
}

} // namespace WebCore

#endif // ENABLE(WEB_RTC)
