// WebKit's RTCPeerConnection on memrium-web-rtc (str0m). Data channels only: no media, no statistics, loopback only.
#include "config.h"

#if ENABLE(WEB_RTC)

#include "Exception.h"
#include "ExceptionCode.h"
#include "JSDOMPromiseDeferred.h"
#include "MediaEndpointConfiguration.h"
#include "PeerConnectionBackend.h"
#include "RTCAnswerOptions.h"
#include "RTCDataChannelHandler.h"
#include "RTCIceCandidate.h"
#include "RTCIceCandidateFields.h"
#include "RTCOfferOptions.h"
#include "RTCPeerConnection.h"
#include "RTCSctpTransportBackend.h"
#include "RTCSessionDescription.h"
#include "Str0mConnection.h"
#include <wtf/MainThread.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/StringToIntegerConversion.h>

namespace WebCore {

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

class Str0mPeerConnectionBackend final : public PeerConnectionBackend, public Str0mConnectionClient {
    WTF_MAKE_TZONE_ALLOCATED(Str0mPeerConnectionBackend);
public:
    explicit Str0mPeerConnectionBackend(RTCPeerConnection& connection)
        : PeerConnectionBackend(connection)
        , m_connection(Str0mConnection::create(*this))
    {
    }

    ~Str0mPeerConnectionBackend() { m_connection->close(); }

    // one count for both of its bases
    void ref() const final { PeerConnectionBackend::ref(); }
    void deref() const final { PeerConnectionBackend::deref(); }

private:
    std::unique_ptr<RTCDataChannelHandler> createDataChannelHandler(const String& label, const RTCDataChannelInit& init) final
    {
        RefPtr channel = m_connection->createChannel(label, init);
        if (!channel)
            return nullptr;
        return makeUnique<Str0mDataChannelHandler>(m_connection.get(), *channel);
    }

    void channelFromThere(Str0mChannel& channel, String&& label) final
    {
        newDataChannel(makeUniqueRef<Str0mDataChannelHandler>(m_connection.get(), channel), WTF::move(label), RTCDataChannelInit { true, { }, { }, { }, false, { } });
    }

    void candidate(String&& candidate) final { m_candidates.append(WTF::move(candidate)); }
    void connected(bool) final { }

    void close() final { m_connection->close(); }
    void doStop() final { m_connection->close(); }

    void doCreateOffer(RTCOfferOptions&&) final
    {
        auto offer = m_connection->offer();
        if (offer.isNull()) {
            createOfferFailed(Exception { ExceptionCode::OperationError, "Only data channels so far: make one first"_s });
            return;
        }
        m_lastOffer = offer;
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
            if (sdp.isNull()) {
                setLocalDescriptionFailed(Exception { ExceptionCode::OperationError, "No offer could be made"_s });
                return;
            }
            m_pendingLocal = sdp;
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
        setLocalDescriptionSucceeded(states(), std::nullopt, nullptr, std::nullopt);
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
        setRemoteDescriptionSucceeded(states(), std::nullopt, nullptr, std::nullopt);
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

    void restartIce() final { }
    bool setConfiguration(MediaEndpointConfiguration&&) final { return true; }
    void gatherDecoderImplementationName(Function<void(String&&)>&& callback) final { callback({ }); }
    void getStats(Ref<DeferredPromise>&& promise) final { promise->reject(ExceptionCode::NotSupportedError); }
    void getStats(RTCRtpSender&, Ref<DeferredPromise>&& promise) final { promise->reject(ExceptionCode::NotSupportedError); }
    void getStats(RTCRtpReceiver&, Ref<DeferredPromise>&& promise) final { promise->reject(ExceptionCode::NotSupportedError); }
    bool isNegotiationNeeded(uint32_t) const final { return true; }
    std::optional<bool> canTrickleIceCandidates() const final { return true; }
    bool isLocalDescriptionSet() const final { return m_hasLocalDescription; }

    const Ref<Str0mConnection> m_connection;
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
