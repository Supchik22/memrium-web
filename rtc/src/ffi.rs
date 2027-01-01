//! The C interface (`include/memrium_rtc.h`), for WebKit's C++.

use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::ptr;

use crate::{ChannelConfig, Notice, Peer, Reliability};

pub const CONNECTED: c_int = 0;
pub const DISCONNECTED: c_int = 1;
pub const CHANNEL_OPEN: c_int = 2;
pub const DATA: c_int = 3;
pub const CHANNEL_CLOSED: c_int = 4;
pub const FAILED: c_int = 5;
pub const CANDIDATE: c_int = 6;
pub const TRACK: c_int = 7;
pub const FRAME: c_int = 8;
pub const KEYFRAME_WANTED: c_int = 9;

type Callback = extern "C" fn(user: *mut c_void, kind: c_int, channel: u32, binary: c_int, data: *const u8, len: usize);

struct User(*mut c_void);
// the C side says its pointer may be used from the peer's thread
unsafe impl Send for User {}

impl User {
    fn get(&self) -> *mut c_void {
        self.0
    }
}

/// # Safety
/// `user` must stay valid, and usable from another thread, until [`memrium_rtc_free`].
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_new(loopback: c_int, callback: Callback, user: *mut c_void) -> *mut Peer {
    let user = User(user);
    let peer = Peer::new(loopback != 0, move |notice| {
        let (kind, channel, binary, data) = match &notice {
            Notice::Connected => (CONNECTED, 0, false, &[][..]),
            Notice::Disconnected => (DISCONNECTED, 0, false, &[][..]),
            Notice::ChannelOpen { channel, label } => (CHANNEL_OPEN, *channel, false, label.as_bytes()),
            Notice::Data { channel, binary, data } => (DATA, *channel, *binary, &data[..]),
            Notice::ChannelClosed { channel } => (CHANNEL_CLOSED, *channel, false, &[][..]),
            Notice::Failed(why) => (FAILED, 0, false, why.as_bytes()),
            Notice::Candidate(c) => (CANDIDATE, 0, false, c.as_bytes()),
            Notice::Track { track } => (TRACK, *track, false, &[][..]),
            Notice::Frame { track, data, .. } => (FRAME, *track, false, &data[..]),
            Notice::KeyframeWanted { track } => (KEYFRAME_WANTED, *track, false, &[][..]),
        };
        // a frame has its time (the low 31 bits) where a channel message says whether it is binary
        let binary = match &notice {
            Notice::Frame { time, .. } => (*time & 0x7fff_ffff) as c_int,
            _ => binary as c_int,
        };
        callback(user.get(), kind, channel, binary, data.as_ptr(), data.len());
    });
    peer.map_or(ptr::null_mut(), |p| Box::into_raw(Box::new(p)))
}

/// # Safety
/// `peer` comes from [`memrium_rtc_new`] and is not used again. Not from the callback.
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_free(peer: *mut Peer) {
    if !peer.is_null() {
        drop(Box::from_raw(peer));
    }
}

fn string(result: Result<String, String>) -> *mut c_char {
    result.ok().and_then(|s| CString::new(s).ok()).map_or(ptr::null_mut(), CString::into_raw)
}

unsafe fn str_of<'a>(s: *const c_char) -> &'a str {
    CStr::from_ptr(s).to_str().unwrap_or("")
}

/// The offer, or null. Free it with [`memrium_rtc_string_free`].
///
/// # Safety
/// `peer` is alive; not from the callback.
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_offer(peer: *const Peer) -> *mut c_char {
    string((*peer).offer())
}

/// # Safety
/// As [`memrium_rtc_offer`]; `offer` is a C string.
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_accept(peer: *const Peer, offer: *const c_char) -> *mut c_char {
    string((*peer).accept(str_of(offer)))
}

/// # Safety
/// As [`memrium_rtc_accept`].
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_answer(peer: *const Peer, answer: *const c_char) -> c_int {
    (*peer).answer(str_of(answer)).is_ok() as c_int
}

/// # Safety
/// As [`memrium_rtc_accept`].
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_candidate(peer: *const Peer, candidate: *const c_char) -> c_int {
    (*peer).candidate(str_of(candidate)).is_ok() as c_int
}

/// The channel's number, or -1. `max_life` (ms), `max_retransmits` and `id` (a channel both sides make themselves)
/// are -1 when the page did not give them.
///
/// # Safety
/// As [`memrium_rtc_accept`].
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_channel(peer: *const Peer, label: *const c_char, protocol: *const c_char, ordered: c_int, max_life: c_int, max_retransmits: c_int, id: c_int) -> c_int {
    let reliability = match (u16::try_from(max_life), u16::try_from(max_retransmits)) {
        (Ok(lifetime), _) => Reliability::MaxPacketLifetime { lifetime },
        (_, Ok(retransmits)) => Reliability::MaxRetransmits { retransmits },
        _ => Reliability::Reliable,
    };
    let config = ChannelConfig { label: str_of(label).into(), protocol: str_of(protocol).into(), ordered: ordered != 0, reliability, negotiated: u16::try_from(id).ok() };
    (*peer).channel_with(config).map_or(-1, |n| n as c_int)
}

/// # Safety
/// `peer` is alive.
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_channel_close(peer: *const Peer, channel: u32) {
    (*peer).close_channel(channel);
}

/// # Safety
/// `peer` is alive; `data` holds `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_send(peer: *const Peer, channel: u32, binary: c_int, data: *const u8, len: usize) {
    let data = if len == 0 { &[][..] } else { std::slice::from_raw_parts(data, len) };
    (*peer).send(channel, binary != 0, data);
}

/// A sound track to send, its number or -1. `stream` may be null.
///
/// # Safety
/// As [`memrium_rtc_accept`].
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_audio(peer: *const Peer, stream: *const c_char) -> c_int {
    let stream = (!stream.is_null()).then(|| str_of(stream));
    (*peer).audio_track(stream).map_or(-1, |n| n as c_int)
}

/// As [`memrium_rtc_audio`], for pictures.
///
/// # Safety
/// As [`memrium_rtc_accept`].
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_video(peer: *const Peer, stream: *const c_char) -> c_int {
    let stream = (!stream.is_null()).then(|| str_of(stream));
    (*peer).video_track(stream).map_or(-1, |n| n as c_int)
}

/// The track's mid, or null. Free it with [`memrium_rtc_string_free`].
///
/// # Safety
/// As [`memrium_rtc_accept`].
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_track_mid(peer: *const Peer, track: u32) -> *mut c_char {
    string((*peer).track_mid(track))
}

/// # Safety
/// `peer` is alive; `data` holds `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_write(peer: *const Peer, track: u32, time: u64, data: *const u8, len: usize) {
    if len != 0 {
        (*peer).write(track, time, std::slice::from_raw_parts(data, len));
    }
}

/// # Safety
/// `s` comes from this library, or is null.
#[no_mangle]
pub unsafe extern "C" fn memrium_rtc_string_free(s: *mut c_char) {
    if !s.is_null() {
        drop(CString::from_raw(s));
    }
}
