#include "config.h"
#include "Str0mConnection.h"

#if ENABLE(WEB_RTC)

#include <wtf/MainThread.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(Str0mChannel);
WTF_MAKE_TZONE_ALLOCATED_IMPL(Str0mConnection);
WTF_MAKE_TZONE_ALLOCATED_IMPL(Str0mDataChannelHandler);

void Str0mChannel::deliver(RTCDataChannelHandlerClient& client, Message&& message)
{
    WTF::switchOn(WTF::move(message),
        [&](RTCDataChannelState state) { client.didChangeReadyState(state); },
        [&](String&& text) { client.didReceiveStringData(text); },
        [&](Vector<uint8_t>&& data) { client.didReceiveRawData(data.span()); });
}

void Str0mChannel::tell(Message&& message)
{
    if (!m_hadClient) {
        m_pending.append(WTF::move(message));
        return;
    }
    if (RefPtr client = m_client.get())
        deliver(*client, WTF::move(message));
}

void Str0mChannel::setClient(RTCDataChannelHandlerClient& client)
{
    m_client = client;
    m_hadClient = true;
    for (auto& message : std::exchange(m_pending, { }))
        deliver(client, WTF::move(message));
}

void Str0mChannel::received(bool binary, Vector<uint8_t>&& data)
{
    if (binary)
        tell(WTF::move(data));
    else
        tell(String::fromUTF8(data.span()));
}

void Str0mChannel::sent(size_t amount)
{
    if (RefPtr client = m_client.get())
        client->bufferedAmountIsDecreasing(amount);
}

Ref<Str0mConnection> Str0mConnection::create(Str0mConnectionClient& client)
{
    return adoptRef(*new Str0mConnection(client));
}

Str0mConnection::Str0mConnection(Str0mConnectionClient& client)
    : m_client(client)
{
    // (loopback: the web process is in a network of its own, there is nothing else in it yet; web/WEB.md)
    m_rtc = memrium_rtc_new(1, said, this);
}

void Str0mConnection::close()
{
    // (the encoders write to the library from their own threads)
    for (auto& outgoing : m_outgoing.values())
        outgoing->stop();
    for (auto& incoming : m_incoming.values())
        incoming->end();
    for (auto& incoming : m_pictures.values())
        incoming->end();
    // joins the library's thread: nothing is said after this
    if (auto* rtc = std::exchange(m_rtc, nullptr))
        memrium_rtc_free(rtc);
}

void Str0mConnection::said(void* user, int kind, uint32_t channel, int binary, const uint8_t* data, size_t length)
{
    Vector<uint8_t> copy;
    if (length)
        copy.append(unsafeMakeSpan(data, length));
    callOnMainThread([connection = Ref { *static_cast<Str0mConnection*>(user) }, kind, channel, binary, copy = WTF::move(copy)]() mutable {
        if (connection->isOpen())
            connection->handle(kind, channel, binary, WTF::move(copy));
    });
}

void Str0mConnection::handle(int kind, uint32_t number, bool binary, Vector<uint8_t>&& data)
{
    RefPtr<Str0mChannel> channel;
    if (auto iterator = m_channels.find(number); iterator != m_channels.end())
        channel = iterator->value.ptr();

    switch (kind) {
    case MEMRIUM_RTC_CONNECTED:
    case MEMRIUM_RTC_DISCONNECTED:
    case MEMRIUM_RTC_FAILED:
        if (m_client)
            m_client->connected(kind == MEMRIUM_RTC_CONNECTED);
        break;
    case MEMRIUM_RTC_CANDIDATE:
        if (m_client)
            m_client->candidate(String::fromUTF8(data.span()));
        break;
    case MEMRIUM_RTC_CHANNEL_OPEN:
        if (channel) {
            channel->opened();
            break;
        }
        if (m_client) {
            // (announced open already; what arrives before it has a listener waits)
            Ref fresh = Str0mChannel::create(number);
            m_channels.add(number, fresh.copyRef());
            m_client->channelFromThere(fresh.get(), String::fromUTF8(data.span()));
        }
        break;
    case MEMRIUM_RTC_DATA:
        if (channel)
            channel->received(binary, WTF::move(data));
        break;
    case MEMRIUM_RTC_CHANNEL_CLOSED:
        if (channel)
            channel->closed();
        break;
    case MEMRIUM_RTC_FRAME:
        if (auto iterator = m_incoming.find(number); iterator != m_incoming.end())
            iterator->value->push(data.span());
        if (auto iterator = m_pictures.find(number); iterator != m_pictures.end())
            iterator->value->push(data.span());
        break;
    case MEMRIUM_RTC_KEYFRAME_WANTED:
        if (auto iterator = m_outgoing.find(number); iterator != m_outgoing.end())
            iterator->value->keyframe();
        break;
    }
}

static String taken(char* text)
{
    if (!text)
        return { };
    String result = String::fromUTF8(text);
    memrium_rtc_string_free(text);
    return result;
}

String Str0mConnection::offer()
{
    return m_rtc ? taken(memrium_rtc_offer(m_rtc)) : String();
}

String Str0mConnection::accept(const String& offer)
{
    return m_rtc ? taken(memrium_rtc_accept(m_rtc, offer.utf8().data())) : String();
}

bool Str0mConnection::answer(const String& answer)
{
    return m_rtc && memrium_rtc_answer(m_rtc, answer.utf8().data());
}

bool Str0mConnection::addCandidate(const String& candidate)
{
    return m_rtc && memrium_rtc_candidate(m_rtc, candidate.utf8().data());
}

std::optional<uint32_t> Str0mConnection::addTrack(bool video, const String& stream)
{
    if (!m_rtc)
        return std::nullopt;
    auto name = stream.utf8();
    const char* of = stream.isEmpty() ? nullptr : name.data();
    int number = video ? memrium_rtc_video(m_rtc, of) : memrium_rtc_audio(m_rtc, of);
    if (number < 0)
        return std::nullopt;
    return number;
}

String Str0mConnection::trackMid(uint32_t number)
{
    return m_rtc ? taken(memrium_rtc_track_mid(m_rtc, number)) : String();
}

// those with a mid; the library numbers them from 0, and ours not yet offered have none
Vector<std::pair<uint32_t, String>> Str0mConnection::tracks()
{
    Vector<std::pair<uint32_t, String>> found;
    for (uint32_t number = 0, missing = 0; missing < 16; ++number) {
        auto mid = trackMid(number);
        if (mid.isNull())
            ++missing;
        else
            found.append({ number, WTF::move(mid) });
    }
    return found;
}

Str0mOutgoing& Str0mConnection::outgoing(uint32_t number, bool video)
{
    return m_outgoing.ensure(number, [&]() -> Ref<Str0mOutgoing> {
        auto sink = [this, number](uint64_t time, std::span<const uint8_t> frame) {
            // stopped, and its thread joined, before m_rtc goes
            if (m_rtc)
                memrium_rtc_write(m_rtc, number, time, frame.data(), frame.size());
        };
        if (video)
            return Str0mOutgoingVideo::create(WTF::move(sink));
        return Str0mOutgoingAudio::create(WTF::move(sink));
    }).iterator->value.get();
}

void Str0mConnection::stopOutgoing(uint32_t number)
{
    if (auto iterator = m_outgoing.find(number); iterator != m_outgoing.end())
        iterator->value->stop();
}

void Str0mConnection::setIncoming(uint32_t number, Ref<Str0mIncomingAudio>&& source)
{
    m_incoming.set(number, WTF::move(source));
}

void Str0mConnection::setIncoming(uint32_t number, Ref<Str0mIncomingVideo>&& source)
{
    m_pictures.set(number, WTF::move(source));
}

RefPtr<Str0mChannel> Str0mConnection::createChannel(const String& label, const RTCDataChannelInit& init)
{
    if (!m_rtc)
        return nullptr;
    int number = memrium_rtc_channel(m_rtc, label.utf8().data(), init.protocol.utf8().data(), init.ordered,
        init.maxPacketLifeTime ? *init.maxPacketLifeTime : -1, init.maxRetransmits ? *init.maxRetransmits : -1,
        init.negotiated && init.id ? *init.id : -1);
    if (number < 0)
        return nullptr;
    Ref channel = Str0mChannel::create(number);
    m_channels.add(number, channel.copyRef());
    return channel;
}

void Str0mConnection::send(Str0mChannel& channel, bool binary, std::span<const uint8_t> data)
{
    if (!m_rtc)
        return;
    memrium_rtc_send(m_rtc, channel.number(), binary, data.data(), data.size());
    // (after `send` has counted it)
    callOnMainThread([channel = Ref { channel }, size = data.size()] {
        channel->sent(size);
    });
}

void Str0mConnection::closeChannel(Str0mChannel& channel)
{
    if (m_rtc)
        memrium_rtc_channel_close(m_rtc, channel.number());
    callOnMainThread([channel = Ref { channel }] {
        channel->closed();
    });
}

} // namespace WebCore

#endif // ENABLE(WEB_RTC)
