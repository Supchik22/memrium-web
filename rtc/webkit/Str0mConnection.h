// One RTCPeerConnection's link to memrium-web-rtc. Everything here is used on the main thread; what the library says on
// its own thread is copied and posted there.
#pragma once

#if ENABLE(WEB_RTC)

#include "RTCDataChannelHandler.h"
#include "RTCDataChannelHandlerClient.h"
#include "Str0mAudio.h"
#include <memrium_rtc.h>
#include <wtf/AbstractRefCountedAndCanMakeWeakPtr.h>
#include <wtf/HashMap.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Variant.h>
#include <wtf/Vector.h>
#include <wtf/WeakPtr.h>
#include <wtf/text/CString.h>

namespace WebCore {

// what a data channel has heard, kept until WebKit gives it someone to tell
class Str0mChannel : public RefCounted<Str0mChannel> {
    WTF_MAKE_TZONE_ALLOCATED(Str0mChannel);
public:
    static Ref<Str0mChannel> create(uint32_t number) { return adoptRef(*new Str0mChannel(number)); }

    uint32_t number() const { return m_number; }
    void setClient(RTCDataChannelHandlerClient&);
    void opened() { tell(RTCDataChannelState::Open); }
    void closed() { tell(RTCDataChannelState::Closed); }
    void received(bool binary, Vector<uint8_t>&&);
    void sent(size_t);

private:
    explicit Str0mChannel(uint32_t number)
        : m_number(number)
    {
    }

    using Message = Variant<RTCDataChannelState, String, Vector<uint8_t>>;
    void tell(Message&&);
    static void deliver(RTCDataChannelHandlerClient&, Message&&);

    uint32_t m_number;
    WeakPtr<RTCDataChannelHandlerClient> m_client;
    bool m_hadClient { false };
    Vector<Message> m_pending;
};

class Str0mConnectionClient : public AbstractRefCountedAndCanMakeWeakPtr<Str0mConnectionClient> {
public:
    virtual ~Str0mConnectionClient() = default;
    virtual void channelFromThere(Str0mChannel&, String&& label) = 0;
    virtual void candidate(String&&) = 0;
    virtual void connected(bool) = 0;
};

class Str0mConnection : public ThreadSafeRefCounted<Str0mConnection, WTF::DestructionThread::Main> {
    WTF_MAKE_TZONE_ALLOCATED(Str0mConnection);
public:
    static Ref<Str0mConnection> create(Str0mConnectionClient&);
    ~Str0mConnection() { close(); }

    bool isOpen() const { return m_rtc; }
    void close();

    // null strings on failure
    String offer();
    String accept(const String& offer);
    bool answer(const String& answer);
    bool addCandidate(const String&);

    RefPtr<Str0mChannel> createChannel(const String& label, const RTCDataChannelInit&);
    void send(Str0mChannel&, bool binary, std::span<const uint8_t>);
    void closeChannel(Str0mChannel&);

    // sound tracks, by the library's numbers; the sender and receiver are kept here to be stopped before the library
    std::optional<uint32_t> addTrack(bool video, const String& stream);
    String trackMid(uint32_t);
    Vector<std::pair<uint32_t, String>> tracks();
    Str0mOutgoing& outgoing(uint32_t, bool video);
    void stopOutgoing(uint32_t);
    void setIncoming(uint32_t, Ref<Str0mIncomingAudio>&&);
    void setIncoming(uint32_t, Ref<Str0mIncomingVideo>&&);

private:
    explicit Str0mConnection(Str0mConnectionClient&);
    static void said(void* user, int kind, uint32_t channel, int binary, const uint8_t* data, size_t length);
    void handle(int kind, uint32_t channel, bool binary, Vector<uint8_t>&&);

    MemriumRtc* m_rtc { nullptr };
    WeakPtr<Str0mConnectionClient> m_client;
    HashMap<uint32_t, Ref<Str0mChannel>, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>> m_channels;
    HashMap<uint32_t, Ref<Str0mOutgoing>, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>> m_outgoing;
    HashMap<uint32_t, Ref<Str0mIncomingAudio>, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>> m_incoming;
    HashMap<uint32_t, Ref<Str0mIncomingVideo>, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>> m_pictures;
};

class Str0mDataChannelHandler final : public RTCDataChannelHandler {
    WTF_MAKE_TZONE_ALLOCATED(Str0mDataChannelHandler);
public:
    Str0mDataChannelHandler(Str0mConnection& connection, Str0mChannel& channel)
        : m_connection(connection)
        , m_channel(channel)
    {
    }

private:
    void setClient(RTCDataChannelHandlerClient& client, std::optional<ScriptExecutionContextIdentifier>) final { m_channel->setClient(client); }
    bool sendStringData(const CString& text) final
    {
        m_connection->send(m_channel.get(), false, byteCast<uint8_t>(text.span()));
        return true;
    }
    bool sendRawData(std::span<const uint8_t> data) final
    {
        m_connection->send(m_channel.get(), true, data);
        return true;
    }
    void close() final { m_connection->closeChannel(m_channel.get()); }

    const Ref<Str0mConnection> m_connection;
    const Ref<Str0mChannel> m_channel;
};

} // namespace WebCore

#endif // ENABLE(WEB_RTC)
