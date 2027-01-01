// WebKit's RTCPeerConnection on memrium-web-rtc (str0m). Data channels, sound and VP8 pictures; statistics are empty; host candidates only.
#include "config.h"

#if ENABLE(WEB_RTC)

#include "Document.h"
#include "Exception.h"
#include "JSDOMMapLike.h"
#include "JSRTCStatsReport.h"
#include "ExceptionCode.h"
#include "JSDOMPromiseDeferred.h"
#include "MediaEndpointConfiguration.h"
#include "MediaStream.h"
#include "MediaStreamPrivate.h"
#include "MediaStreamTrack.h"
#include "PeerConnectionBackend.h"
#include "RTCAnswerOptions.h"
#include "RTCDataChannelHandler.h"
#include "RTCIceCandidate.h"
#include "RTCIceCandidateFields.h"
#include "RTCOfferOptions.h"
#include "RTCPeerConnection.h"
#include "RTCDTMFSenderBackend.h"
#include "RTCDtlsTransportBackend.h"
#include "RTCRtpCodec.h"
#include "RTCRtpReceiver.h"
#include "RTCRtpReceiverBackend.h"
#include "RTCRtpSendParameters.h"
#include "RTCRtpSender.h"
#include "RTCRtpSenderBackend.h"
#include "RTCRtpTransceiver.h"
#include "RTCRtpTransceiverBackend.h"
#include "RTCRtpTransformBackend.h"
#include "RTCSctpTransportBackend.h"
#include "RTCSessionDescription.h"
#include "RTCStatsReport.h"
#include "RTCRtpTransceiverDirection.h"
#include "Str0mConnection.h"
#include "Str0mTransports.h"
#include <wtf/MainThread.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/StringToIntegerConversion.h>

namespace WebCore {

// what the page asks for, beside what the library says of it (web/rtc/src/lib.rs)
static void note(const char* what)
{
    if (g_getenv("MEMRIUM_WEB_RTC_LOG"))
        WTFLogAlways("memrium-rtc: page: %s", what);
}

// RFC 8839: candidate:foundation component transport priority address port typ type [name value]...
// (WebKit takes this from its backend)
std::optional<RTCIceCandidateFields> parseIceCandidateSDP(const String& sdp)
{
    auto line = sdp.startsWith("a="_s) ? sdp.substring(2) : sdp;
    if (!line.startsWith("candidate:"_s))
        return std::nullopt;
    auto words = line.substring(10).split(' ');
    if (words.size() < 8 || words[6] != "typ"_s)
        return std::nullopt;

    RTCIceCandidateFields fields;
    fields.foundation = words[0];
    auto component = parseInteger<unsigned>(words[1]);
    auto priority = parseInteger<unsigned>(words[3]);
    auto port = parseInteger<unsigned short>(words[5]);
    if (!component || (*component != 1 && *component != 2) || !priority || !port)
        return std::nullopt;
    fields.component = *component == 1 ? RTCIceComponent::Rtp : RTCIceComponent::Rtcp;
    fields.priority = *priority;
    fields.address = words[4];
    fields.port = *port;

    auto transport = words[2].convertToASCIILowercase();
    if (transport != "udp"_s && transport != "tcp"_s)
        return std::nullopt;
    fields.protocol = transport == "udp"_s ? RTCIceProtocol::Udp : RTCIceProtocol::Tcp;

    auto& type = words[7];
    if (type == "host"_s)
        fields.type = RTCIceCandidateType::Host;
    else if (type == "srflx"_s)
        fields.type = RTCIceCandidateType::Srflx;
    else if (type == "prflx"_s)
        fields.type = RTCIceCandidateType::Prflx;
    else if (type == "relay"_s)
        fields.type = RTCIceCandidateType::Relay;
    else
        return std::nullopt;

    for (size_t i = 8; i + 1 < words.size(); i += 2) {
        if (words[i] == "raddr"_s)
            fields.relatedAddress = words[i + 1];
        else if (words[i] == "rport"_s)
            fields.relatedPort = parseInteger<unsigned short>(words[i + 1]);
        else if (words[i] == "ufrag"_s)
            fields.usernameFragment = words[i + 1];
        else if (words[i] == "tcptype"_s) {
            if (words[i + 1] == "active"_s)
                fields.tcpType = RTCIceTcpCandidateType::Active;
            else if (words[i + 1] == "passive"_s)
                fields.tcpType = RTCIceTcpCandidateType::Passive;
            else if (words[i + 1] == "so"_s)
                fields.tcpType = RTCIceTcpCandidateType::So;
        }
    }
    return fields;
}

// encoded transforms are not offered; WebKit asks for an object all the same
class Str0mTransformBackend final : public RTCRtpTransformBackend {
public:
    static Ref<RTCRtpTransformBackend> create(Side side, bool video) { return adoptRef(*new Str0mTransformBackend(side, video)); }

private:
    Str0mTransformBackend(Side side, bool video)
        : m_side(side)
        , m_video(video)
    {
    }

    void setTransformableFrameCallback(Callback&&) final { }
    void clearTransformableFrameCallback() final { }
    void processTransformedFrame(RTCRtpTransformableFrame&) final { }
    MediaType mediaType() const final { return m_video ? MediaType::Video : MediaType::Audio; }
    Side side() const final { return m_side; }
    bool requestKeyFrame(const String&) final { return false; }

    Side m_side;
    bool m_video;
};

class Str0mSenderBackend final : public RTCRtpSenderBackend, public RefCounted<Str0mSenderBackend> {
public:
    static Ref<Str0mSenderBackend> create(Str0mConnection& connection, Str0mTransportState& transport, uint32_t number, bool video) { return adoptRef(*new Str0mSenderBackend(connection, transport, number, video)); }

    void ref() const final { RefCounted::ref(); }
    void deref() const final { RefCounted::deref(); }

private:
    Str0mSenderBackend(Str0mConnection& connection, Str0mTransportState& transport, uint32_t number, bool video)
        : m_connection(connection)
        , m_transport(transport)
        , m_number(number)
        , m_video(video)
    {
    }

    bool replaceTrack(RTCRtpSender&, MediaStreamTrack* track) final
    {
        note(!track ? "replaceTrack none" : m_video ? "replaceTrack video" : "replaceTrack audio");
        if (!m_connection->isOpen())
            return false;
        m_connection->outgoing(m_number, m_video).setTrack(track ? RefPtr { &track->privateTrack() } : nullptr);
        return true;
    }
    RTCRtpSendParameters getParameters() const final { return { }; }
    void setParameters(const RTCRtpSendParameters&, DOMPromiseDeferred<void>&& promise) final { note("setParameters (refused)"); promise.reject(ExceptionCode::NotSupportedError); }
    std::unique_ptr<RTCDTMFSenderBackend> createDTMFBackend() final { return nullptr; }
    Ref<RTCRtpTransformBackend> rtcRtpTransformBackend() final { return Str0mTransformBackend::create(RTCRtpTransformBackend::Side::Sender, m_video); }
    void setMediaStreamIds(const FixedVector<String>&) final { }
    std::unique_ptr<RTCDtlsTransportBackend> dtlsTransportBackend() final { return makeUnique<Str0mDtlsBackend>(m_transport.get()); }

    const Ref<Str0mConnection> m_connection;
    const Ref<Str0mTransportState> m_transport;
    const uint32_t m_number;
    const bool m_video;
};

class Str0mReceiverBackend final : public RTCRtpReceiverBackend {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(Str0mReceiverBackend);
public:
    Str0mReceiverBackend(Str0mTransportState& transport, bool video)
        : m_transport(transport)
        , m_video(video)
    {
    }

private:
    Ref<RTCRtpTransformBackend> rtcRtpTransformBackend() final { return Str0mTransformBackend::create(RTCRtpTransformBackend::Side::Receiver, m_video); }
    std::unique_ptr<RTCDtlsTransportBackend> dtlsTransportBackend() final { return makeUnique<Str0mDtlsBackend>(m_transport.get()); }

    const Ref<Str0mTransportState> m_transport;
    const bool m_video;
};

class Str0mTransceiverBackend final : public RTCRtpTransceiverBackend {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(Str0mTransceiverBackend);
public:
    Str0mTransceiverBackend(Str0mConnection& connection, uint32_t number)
        : m_connection(connection)
        , m_number(number)
    {
    }

    uint32_t number() const { return m_number; }
    void wanted(RTCRtpTransceiverDirection direction) { m_direction = direction; }
    void setCurrent(RTCRtpTransceiverDirection direction) { m_current = direction; }

private:
    RTCRtpTransceiverDirection direction() const final { return m_direction; }
    std::optional<RTCRtpTransceiverDirection> currentDirection() const final { return m_current; }
    // (kept for the page to read; the library sends and receives on every track)
    void setDirection(RTCRtpTransceiverDirection direction) final { m_direction = direction; }
    String mid() final { return m_connection->trackMid(m_number); }
    void stop() final { m_connection->stopOutgoing(m_number); m_stopped = true; }
    bool stopped() const final { return m_stopped; }
    ExceptionOr<void> setCodecPreferences(const Vector<RTCRtpCodec>&) final { note("setCodecPreferences (ignored)"); return { }; }

    const Ref<Str0mConnection> m_connection;
    const uint32_t m_number;
    RTCRtpTransceiverDirection m_direction { RTCRtpTransceiverDirection::Sendrecv };
    std::optional<RTCRtpTransceiverDirection> m_current;
    bool m_stopped { false };
};

class Str0mPeerConnectionBackend final : public PeerConnectionBackend, public Str0mConnectionClient {
    WTF_MAKE_TZONE_ALLOCATED(Str0mPeerConnectionBackend);
public:
    explicit Str0mPeerConnectionBackend(RTCPeerConnection& connection)
        : PeerConnectionBackend(connection)
        , m_connection(Str0mConnection::create(*this))
        , m_transport(Str0mTransportState::create())
    {
        note("new RTCPeerConnection");
    }

    ~Str0mPeerConnectionBackend() { m_connection->close(); }

    // one count for both of its bases
    void ref() const final { PeerConnectionBackend::ref(); }
    void deref() const final { PeerConnectionBackend::deref(); }

private:
    // a sender with its receiver, for the library's track `number`
    RTCRtpTransceiver* newTransceiver(uint32_t number, bool video, RefPtr<MediaStreamTrack>&& sent)
    {
        Ref connection = m_peerConnection.get();
        RefPtr context = connection->scriptExecutionContext();
        if (!context)
            return nullptr;
        auto& document = downcast<Document>(*context);

        RefPtr<RealtimeMediaSource> incoming;
        if (video) {
            auto source = Str0mIncomingVideo::create(createVersion4UUIDString());
            m_connection->setIncoming(number, source.copyRef());
            incoming = WTF::move(source);
        } else {
            auto source = Str0mIncomingAudio::create(createVersion4UUIDString());
            m_connection->setIncoming(number, source.copyRef());
            incoming = WTF::move(source);
        }
        // (until its first frame arrives)
        incoming->setMuted(true);
        Ref heard = MediaStreamTrack::create(document, MediaStreamTrackPrivate::create(document.logger(), incoming.releaseNonNull(), createVersion4UUIDString()));
        Ref receiver = RTCRtpReceiver::create(*this, WTF::move(heard), makeUniqueRef<Str0mReceiverBackend>(m_transport.get(), video));

        Ref senderBackend = Str0mSenderBackend::create(m_connection.get(), m_transport.get(), number, video);
        RefPtr<RTCRtpSender> sender;
        if (sent) {
            m_connection->outgoing(number, video).setTrack(RefPtr { &sent->privateTrack() });
            sender = RTCRtpSender::create(connection.get(), sent.releaseNonNull(), WTF::move(senderBackend));
        } else
            sender = RTCRtpSender::create(connection.get(), video ? "video"_s : "audio"_s, WTF::move(senderBackend));

        Ref transceiver = RTCRtpTransceiver::create(sender.releaseNonNull(), WTF::move(receiver), makeUniqueRef<Str0mTransceiverBackend>(m_connection.get(), number));
        auto* added = transceiver.ptr();
        connection->addInternalTransceiver(WTF::move(transceiver));
        return added;
    }

    ExceptionOr<Ref<RTCRtpSender>> addTrack(MediaStreamTrack& track, FixedVector<String>&& streamIds) final
    {
        note(track.kind() == "video"_s ? "addTrack video" : "addTrack audio");
        // a track the other side's offer brought and that sends nothing of ours yet takes it
        Ref connection = m_peerConnection.get();
        for (auto& transceiver : connection->currentTransceivers()) {
            Ref sender = transceiver->sender();
            if (transceiver->stopped() || sender->track() || sender->trackKind() != track.kind())
                continue;
            m_connection->outgoing(static_cast<Str0mTransceiverBackend&>(transceiver->backend()).number(), track.kind() == "video"_s).setTrack(RefPtr { &track.privateTrack() });
            sender->setTrack(Ref { track });
            needsNegotiation();
            return Ref { sender };
        }

        bool video = track.kind() == "video"_s;
        auto number = m_connection->addTrack(video, streamIds.isEmpty() ? String() : streamIds[0]);
        RefPtr<RTCRtpTransceiver> transceiver = number ? newTransceiver(*number, video, RefPtr { &track }) : nullptr;
        if (!transceiver)
            return Exception { ExceptionCode::InvalidStateError, "The connection is closed"_s };
        needsNegotiation();
        return Ref { transceiver->sender() };
    }

    // The tracks of the other side's description: a transceiver for each new one, and what the page is told
    // of them (WebKit fires the `track` events from this).
    TransceiverStates remoteTracks(const String& sdp)
    {
        struct Section {
            String mid;
            bool sends { true };
            bool video { false };
            String stream;
        };
        Vector<Section> sections;
        bool media = false;
        for (auto line : sdp.split('\n')) {
            line = line.trim(isASCIIWhitespace<char16_t>);
            if (line.startsWith("m="_s)) {
                media = line.startsWith("m=audio "_s) || line.startsWith("m=video "_s);
                if (media) {
                    sections.append({ });
                    sections.last().video = line.startsWith("m=video "_s);
                }
            } else if (!media)
                continue;
            else if (line.startsWith("a=mid:"_s))
                sections.last().mid = line.substring(6);
            else if (line == "a=recvonly"_s || line == "a=inactive"_s)
                sections.last().sends = false;
            else if (line.startsWith("a=msid:"_s)) {
                auto name = line.substring(7).split(' ');
                if (!name.isEmpty() && name[0] != "-"_s)
                    sections.last().stream = name[0];
            }
        }

        Ref connection = m_peerConnection.get();
        auto known = m_connection->tracks();
        TransceiverStates states;
        for (auto& section : sections) {
            auto track = known.findIf([&](auto& item) { return item.second == section.mid; });
            if (track == notFound)
                continue;
            uint32_t number = known[track].first;
            RefPtr<RTCRtpTransceiver> transceiver;
            for (auto& existing : connection->currentTransceivers()) {
                if (static_cast<Str0mTransceiverBackend&>(existing->backend()).number() == number)
                    transceiver = existing.ptr();
            }
            if (!transceiver)
                transceiver = newTransceiver(number, section.video, nullptr);
            if (!transceiver)
                continue;

            auto direction = section.sends ? RTCRtpTransceiverDirection::Sendrecv : RTCRtpTransceiverDirection::Sendonly;
            static_cast<Str0mTransceiverBackend&>(transceiver->backend()).setCurrent(direction);
            Vector<Ref<MediaStream>> streams;
            if (!section.stream.isNull()) {
                if (RefPtr stream = streamNamed(section.stream))
                    streams.append(stream.releaseNonNull());
            }
            std::optional<RTCRtpTransceiverDirection> fired;
            if (section.sends)
                fired = RTCRtpTransceiverDirection::Recvonly;
            states.append({ section.mid, WTF::move(streams), fired });
        }
        return states;
    }

    RefPtr<MediaStream> streamNamed(const String& name)
    {
        if (auto found = m_streams.find(name); found != m_streams.end())
            return found->value.copyRef();
        RefPtr context = Ref { m_peerConnection.get() }->scriptExecutionContext();
        if (!context)
            return nullptr;
        auto& document = downcast<Document>(*context);
        Ref stream = MediaStream::create(document, MediaStreamPrivate::create(document.logger(), { }, String { name }), MediaStream::AllowEventTracks::Yes);
        m_streams.add(name, stream.copyRef());
        return stream;
    }

    std::unique_ptr<RTCDataChannelHandler> createDataChannelHandler(const String& label, const RTCDataChannelInit& init) final
    {
        RefPtr channel = m_connection->createChannel(label, init);
        if (!channel)
            return nullptr;
        if (!std::exchange(m_hasChannel, true))
            needsNegotiation();
        return makeUnique<Str0mDataChannelHandler>(m_connection.get(), *channel);
    }

    void channelFromThere(Str0mChannel& channel, String&& label) final
    {
        newDataChannel(makeUniqueRef<Str0mDataChannelHandler>(m_connection.get(), channel), WTF::move(label), RTCDataChannelInit { true, { }, { }, { }, false, { } });
    }

    void candidate(String&& candidate) final { m_candidates.append(WTF::move(candidate)); }
    void connected(bool up) final { m_transport->set(up ? Str0mTransportState::State::Connected : Str0mTransportState::State::Disconnected); }

    void needsNegotiation() { markAsNeedingNegotiation(++m_wanted); }

    void close() final { note("close"); m_connection->close(); }
    void doStop() final { m_connection->close(); }

    void doCreateOffer(RTCOfferOptions&&) final
    {
        auto offer = m_connection->offer();
        // asked again with nothing new (Meet does, once connected): the last one still says how things are
        if (offer.isNull())
            offer = m_lastOffer;
        if (offer.isNull()) {
            createOfferFailed(Exception { ExceptionCode::OperationError, "Nothing to offer: add a track or a data channel first"_s });
            return;
        }
        createOfferSucceeded(WTF::move(offer));
    }

    void doCreateAnswer(RTCAnswerOptions&&) final
    {
        if (m_lastAnswer.isNull()) {
            createAnswerFailed(Exception { ExceptionCode::InvalidStateError, "No offer to answer"_s });
            return;
        }
        createAnswerSucceeded(String { m_lastAnswer });
    }

    // null: the one that fits the state
    void doSetLocalDescription(const RTCSessionDescription* description) final
    {
        auto type = description ? description->type() : m_state == RTCSignalingState::HaveRemoteOffer ? RTCSdpType::Answer : RTCSdpType::Offer;
        String sdp = description ? description->sdp() : String();
        switch (type) {
        case RTCSdpType::Offer:
            if (sdp.isEmpty())
                sdp = m_connection->offer();
            // nothing new since the last one: str0m makes no offer then, the last still says how things are
            if (sdp.isNull())
                sdp = m_lastOffer;
            if (sdp.isNull()) {
                setLocalDescriptionFailed(Exception { ExceptionCode::OperationError, "No offer could be made"_s });
                return;
            }
            m_pendingLocal = sdp;
            m_lastOffer = sdp;
            m_offered = m_wanted;
            m_state = RTCSignalingState::HaveLocalOffer;
            break;
        case RTCSdpType::Answer:
        case RTCSdpType::Pranswer:
            if (m_state != RTCSignalingState::HaveRemoteOffer) {
                setLocalDescriptionFailed(Exception { ExceptionCode::InvalidStateError, "No remote offer"_s });
                return;
            }
            // (str0m's answer was made when the offer came; a page's edits to it are not used)
            m_currentLocal = { RTCSdpType::Answer, m_lastAnswer };
            m_currentRemote = { RTCSdpType::Offer, std::exchange(m_pendingRemote, { }) };
            m_state = RTCSignalingState::Stable;
            break;
        case RTCSdpType::Rollback:
            m_pendingLocal = { };
            m_pendingRemote = { };
            m_state = RTCSignalingState::Stable;
            break;
        }
        m_hasLocalDescription = true;
        auto sctp = described(description ? description->sdp() : m_state == RTCSignalingState::Stable ? m_currentLocal.second : m_pendingLocal);
        setLocalDescriptionSucceeded(states(), std::nullopt, WTF::move(sctp), 262144);
        tellCandidates();
    }

    void doSetRemoteDescription(const RTCSessionDescription& description) final
    {
        switch (description.type()) {
        case RTCSdpType::Offer:
            m_lastAnswer = m_connection->accept(description.sdp());
            if (m_lastAnswer.isNull()) {
                setRemoteDescriptionFailed(Exception { ExceptionCode::OperationError, "The offer could not be taken"_s });
                return;
            }
            m_pendingRemote = description.sdp();
            m_state = RTCSignalingState::HaveRemoteOffer;
            break;
        case RTCSdpType::Answer:
        case RTCSdpType::Pranswer:
            if (!m_connection->answer(description.sdp())) {
                setRemoteDescriptionFailed(Exception { ExceptionCode::OperationError, "The answer could not be taken"_s });
                return;
            }
            m_currentRemote = { RTCSdpType::Answer, description.sdp() };
            m_currentLocal = { RTCSdpType::Offer, std::exchange(m_pendingLocal, { }) };
            m_state = RTCSignalingState::Stable;
            break;
        case RTCSdpType::Rollback:
            m_pendingLocal = { };
            m_pendingRemote = { };
            m_state = RTCSignalingState::Stable;
            break;
        }
        std::optional<TransceiverStates> tracks;
        if (description.type() != RTCSdpType::Rollback)
            tracks = remoteTracks(description.sdp());
        auto sctp = described(description.sdp());
        setRemoteDescriptionSucceeded(states(), WTF::move(tracks), WTF::move(sctp), 262144);
    }

    // after a description is set: the transports appear, and connect once both sides have spoken
    std::unique_ptr<RTCSctpTransportBackend> described(const String& sdp)
    {
        if (m_state == RTCSignalingState::Stable && !m_currentRemote.second.isNull()) {
            m_negotiated = m_offered;
            if (!std::exchange(m_connecting, true))
                callOnMainThread([transport = m_transport] { transport->startConnecting(); });
        }
        bool channels = sdp.contains("m=application"_s) || m_hasSctp;
        m_hasSctp = channels;
        if (!channels)
            return nullptr;
        return makeUnique<Str0mSctpBackend>(m_transport.get());
    }

    ExceptionOr<Ref<RTCRtpTransceiver>> added(const String& kind, RefPtr<MediaStreamTrack>&& track, const RTCRtpTransceiverInit& init)
    {
        bool video = kind == "video"_s;
        note(video ? "addTransceiver video" : "addTransceiver audio");
        auto number = m_connection->addTrack(video, init.streams.isEmpty() ? String() : init.streams[0]->id());
        RefPtr<RTCRtpTransceiver> transceiver = number ? newTransceiver(*number, video, WTF::move(track)) : nullptr;
        if (!transceiver)
            return Exception { ExceptionCode::InvalidStateError, "The connection is closed"_s };
        static_cast<Str0mTransceiverBackend&>(transceiver->backend()).wanted(init.direction);
        needsNegotiation();
        return transceiver.releaseNonNull();
    }

    ExceptionOr<Ref<RTCRtpTransceiver>> addTransceiver(const String& kind, const RTCRtpTransceiverInit& init, IgnoreNegotiationNeededFlag) final
    {
        return added(kind, nullptr, init);
    }

    ExceptionOr<Ref<RTCRtpTransceiver>> addTransceiver(Ref<MediaStreamTrack>&& track, const RTCRtpTransceiverInit& init) final
    {
        auto kind = track->kind();
        return added(kind, RefPtr<MediaStreamTrack> { WTF::move(track) }, init);
    }

    DescriptionStates states() const
    {
        auto type = [](const String& sdp, RTCSdpType type) -> std::optional<RTCSdpType> {
            if (sdp.isNull())
                return std::nullopt;
            return type;
        };
        return {
            m_state,
            type(m_currentLocal.second, m_currentLocal.first), m_currentLocal.second,
            type(m_pendingLocal, RTCSdpType::Offer), m_pendingLocal,
            type(m_currentRemote.second, m_currentRemote.first), m_currentRemote.second,
            type(m_pendingRemote, RTCSdpType::Offer), m_pendingRemote,
        };
    }

    // after the description they belong to; the library's are all known by then
    void tellCandidates()
    {
        callOnMainThread([weak = WeakPtr<Str0mConnectionClient> { *this }] {
            RefPtr self = static_cast<Str0mPeerConnectionBackend*>(weak.get());
            if (!self || !self->m_connection->isOpen() || self->m_candidates.isEmpty())
                return;
            self->iceGatheringStateChanged(RTCIceGatheringState::Gathering);
            for (auto& candidate : std::exchange(self->m_candidates, { }))
                self->newICECandidate(WTF::move(candidate), "0"_s, 0, { }, std::nullopt);
            callOnMainThread([weak] {
                if (RefPtr backend = static_cast<Str0mPeerConnectionBackend*>(weak.get()); backend && backend->m_connection->isOpen())
                    backend->doneGatheringCandidates();
            });
        });
    }

    void doAddIceCandidate(RTCIceCandidate& candidate, AddIceCandidateCallback&& callback) final
    {
        // (names ending in .local are not understood yet; the addresses in the description still are)
        m_connection->addCandidate(candidate.candidate());
        callback(std::optional<DescriptionStates> { });
    }

    void restartIce() final { note("restartIce (ignored)"); }
    bool setConfiguration(MediaEndpointConfiguration&&) final { note("setConfiguration (ignored)"); return true; }
    void gatherDecoderImplementationName(Function<void(String&&)>&& callback) final { callback({ }); }
    // (an empty report: sites read what is there)
    static void emptyStats(DeferredPromise& promise) { promise.resolve<IDLInterface<RTCStatsReport>>(RTCStatsReport::create([](auto&) { })); }
    void getStats(Ref<DeferredPromise>&& promise) final { emptyStats(promise.get()); }
    void getStats(RTCRtpSender&, Ref<DeferredPromise>&& promise) final { emptyStats(promise.get()); }
    void getStats(RTCRtpReceiver&, Ref<DeferredPromise>&& promise) final { emptyStats(promise.get()); }
    bool isNegotiationNeeded(uint32_t event) const final { return event > m_negotiated; }
    std::optional<bool> canTrickleIceCandidates() const final { return true; }
    bool isLocalDescriptionSet() const final { return m_hasLocalDescription; }

    const Ref<Str0mConnection> m_connection;
    const Ref<Str0mTransportState> m_transport;
    HashMap<String, Ref<MediaStream>> m_streams;
    // negotiation-needed events: asked for, in the offer being made, agreed
    uint32_t m_wanted { 0 };
    uint32_t m_offered { 0 };
    uint32_t m_negotiated { 0 };
    bool m_hasChannel { false };
    bool m_hasSctp { false };
    bool m_connecting { false };
    RTCSignalingState m_state { RTCSignalingState::Stable };
    std::pair<RTCSdpType, String> m_currentLocal { RTCSdpType::Offer, { } };
    std::pair<RTCSdpType, String> m_currentRemote { RTCSdpType::Offer, { } };
    String m_pendingLocal;
    String m_pendingRemote;
    String m_lastOffer;
    String m_lastAnswer;
    Vector<String> m_candidates;
    bool m_hasLocalDescription { false };
};

WTF_MAKE_TZONE_ALLOCATED_IMPL(Str0mPeerConnectionBackend);

static const std::unique_ptr<PeerConnectionBackend> createStr0mPeerConnectionBackend(RTCPeerConnection& connection, MediaEndpointConfiguration&&)
{
    // (`makeUnique` refuses what counts references; this one's count is the RTCPeerConnection's)
    return std::unique_ptr<PeerConnectionBackend>(new Str0mPeerConnectionBackend(connection));
}

CreatePeerConnectionBackend PeerConnectionBackend::create = createStr0mPeerConnectionBackend;

} // namespace WebCore

#endif // ENABLE(WEB_RTC)
