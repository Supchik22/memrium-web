// str0m has one transport for everything: these tell WebKit its state as ICE's, DTLS's and SCTP's, which is where
// `connectionState`, `iceConnectionState` and `sctp` come from.
#pragma once

#if ENABLE(WEB_RTC)

#include "RTCDtlsTransportBackend.h"
#include "RTCDtlsTransportState.h"
#include "RTCIceCandidate.h"
#include "RTCIceTransportBackend.h"
#include "RTCIceTransportState.h"
#include "RTCSctpTransportBackend.h"
#include "RTCSctpTransportState.h"
#include <JavaScriptCore/ArrayBuffer.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>
#include <wtf/WeakPtr.h>

namespace WebCore {

class Str0mTransportState : public RefCounted<Str0mTransportState> {
public:
    enum class State { New, Connecting, Connected, Disconnected, Failed };
    static Ref<Str0mTransportState> create() { return adoptRef(*new Str0mTransportState); }

    void set(State state)
    {
        if (state == m_state)
            return;
        m_state = state;
        // (a client may come or go while being told)
        for (auto& client : copyToVector(m_dtls))
            tell(client);
        for (auto& client : copyToVector(m_ice))
            tell(client);
        for (auto& client : copyToVector(m_sctp))
            tell(client);
    }

    // not over what has already happened
    void startConnecting()
    {
        if (m_state == State::New)
            set(State::Connecting);
    }

    void add(RTCDtlsTransportBackendClient& client) { m_dtls.append(client); tell(client); }
    void add(RTCIceTransportBackendClient& client) { m_ice.append(client); tell(client); }
    void add(RTCSctpTransportBackendClient& client) { m_sctp.append(client); tell(client); }

private:
    Str0mTransportState() = default;

    void tell(const WeakPtr<RTCDtlsTransportBackendClient>& weak)
    {
        RefPtr client = weak.get();
        if (!client || m_state == State::New)
            return;
        auto state = m_state == State::Connecting ? RTCDtlsTransportState::Connecting : m_state == State::Failed ? RTCDtlsTransportState::Failed : RTCDtlsTransportState::Connected;
        client->onStateChanged(state, { });
    }

    void tell(const WeakPtr<RTCIceTransportBackendClient>& weak)
    {
        RefPtr client = weak.get();
        if (!client || m_state == State::New)
            return;
        client->onStateChanged(m_state == State::Connecting ? RTCIceTransportState::Checking
            : m_state == State::Disconnected ? RTCIceTransportState::Disconnected
            : m_state == State::Failed ? RTCIceTransportState::Failed : RTCIceTransportState::Connected);
    }

    void tell(const WeakPtr<RTCSctpTransportBackendClient>& weak)
    {
        RefPtr client = weak.get();
        if (!client || m_state == State::New)
            return;
        if (m_state == State::Connecting)
            client->onStateChanged(RTCSctpTransportState::Connecting, std::nullopt, std::nullopt);
        else if (m_state == State::Connected)
            client->onStateChanged(RTCSctpTransportState::Connected, 262144, 65535);
    }

    State m_state { State::New };
    // (never taken out: a transport lives as long as its connection)
    Vector<WeakPtr<RTCDtlsTransportBackendClient>> m_dtls;
    Vector<WeakPtr<RTCIceTransportBackendClient>> m_ice;
    Vector<WeakPtr<RTCSctpTransportBackendClient>> m_sctp;
};

class Str0mIceBackend final : public RTCIceTransportBackend {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(Str0mIceBackend);
public:
    explicit Str0mIceBackend(Str0mTransportState& state)
        : m_state(state)
    {
    }

private:
    const void* backend() const final { return m_state.ptr(); }
    void registerClient(RTCIceTransportBackendClient& client) final { m_state->add(client); }
    void unregisterClient() final { }

    const Ref<Str0mTransportState> m_state;
};

class Str0mDtlsBackend final : public RTCDtlsTransportBackend {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(Str0mDtlsBackend);
public:
    explicit Str0mDtlsBackend(Str0mTransportState& state)
        : m_state(state)
    {
    }

private:
    const void* backend() const final { return m_state.ptr(); }
    UniqueRef<RTCIceTransportBackend> iceTransportBackend() final { return makeUniqueRef<Str0mIceBackend>(m_state.get()); }
    void registerClient(RTCDtlsTransportBackendClient& client) final { m_state->add(client); }
    void unregisterClient() final { }

    const Ref<Str0mTransportState> m_state;
};

class Str0mSctpBackend final : public RTCSctpTransportBackend {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(Str0mSctpBackend);
public:
    explicit Str0mSctpBackend(Str0mTransportState& state)
        : m_state(state)
    {
    }

private:
    const void* backend() const final { return m_state.ptr(); }
    UniqueRef<RTCDtlsTransportBackend> dtlsTransportBackend() final { return makeUniqueRef<Str0mDtlsBackend>(m_state.get()); }
    void registerClient(RTCSctpTransportBackendClient& client) final { m_state->add(client); }
    void unregisterClient() final { }

    const Ref<Str0mTransportState> m_state;
};

} // namespace WebCore

#endif // ENABLE(WEB_RTC)
