//! One [`Peer`] is one `RTCPeerConnection`: a thread that owns the str0m state, a UDP socket for every local address
//! and a thread reading each. str0m does no I/O of its own. No STUN or TURN yet (host candidates only).
//! Sound goes through as Opus frames and pictures as VP8 ones: encoding and decoding are the caller's (GStreamer in
//! WebKit).

pub mod ffi;

use std::io::ErrorKind;
use std::net::{IpAddr, SocketAddr, UdpSocket};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

use str0m::change::{SdpAnswer, SdpOffer, SdpPendingOffer};
use str0m::channel::ChannelId;
pub use str0m::channel::{ChannelConfig, Reliability};
use str0m::format::Codec;
use str0m::media::{Direction, Frequency, KeyframeRequestKind, MediaKind, MediaTime, Mid};
use str0m::net::{Protocol, Receive};
use str0m::{Candidate, Event, IceConnectionState, Input, Output, Rtc};

/// What a peer tells its owner, on the peer's own thread: do not call [`Peer`] methods that answer from there.
#[derive(Debug, PartialEq)]
pub enum Notice {
    Connected,
    Disconnected,
    ChannelOpen { channel: u32, label: String },
    Data { channel: u32, binary: bool, data: Vec<u8> },
    ChannelClosed { channel: u32 },
    /// The other side's description has a track; [`Peer::write`] on it sends ours back.
    Track { track: u32 },
    /// One Opus or VP8 frame; `time` is its place in the stream, at 48 kHz for sound and 90 kHz for pictures.
    Frame { track: u32, time: u64, data: Vec<u8> },
    /// The other side cannot go on decoding our pictures: the next one has to be a keyframe.
    KeyframeWanted { track: u32 },
    /// An address of ours, told once our description is made (it is in the description too).
    Candidate(String),
    /// The connection is over for good (an error in the protocol).
    Failed(String),
}

type Reply<T> = Sender<Result<T, String>>;

/// `MEMRIUM_WEB_RTC_LOG=1`: what is asked and what fails, on stderr. Descriptions (with addresses) are in it.
macro_rules! log {
    ($($what:tt)*) => {
        if std::env::var_os("MEMRIUM_WEB_RTC_LOG").is_some() {
            eprintln!("memrium-rtc: {}", format_args!($($what)*));
        }
    };
}

enum Command {
    Packet { local: SocketAddr, source: SocketAddr, data: Vec<u8> },
    Offer(Reply<String>),
    Accept(String, Reply<String>),
    Answer(String, Reply<()>),
    Candidate(String, Reply<()>),
    Channel(ChannelConfig, Reply<u32>),
    CloseChannel(u32),
    Send { channel: u32, binary: bool, data: Vec<u8> },
    Track(MediaKind, Option<String>, Reply<u32>),
    TrackMid(u32, Reply<String>),
    Frame { track: u32, time: u64, data: Vec<u8> },
    Close,
}

pub struct Peer {
    commands: Sender<Command>,
    thread: Option<thread::JoinHandle<()>>,
}

impl Peer {
    /// `loopback`: also offer 127.0.0.1 (tests, or a computer without a network).
    pub fn new(loopback: bool, notify: impl FnMut(Notice) + Send + 'static) -> Result<Peer, String> {
        let (commands, inbox) = mpsc::channel();
        // Only what the engine can decode is offered: offered more, the other side picks it (Meet sent VP9 or
        // the like) and nothing of it is shown.
        let mut config = Rtc::builder().clear_codecs().enable_opus(true, false).enable_vp8(true);
        if std::env::var_os("MEMRIUM_WEB_RTC_LOG").is_some() {
            config = config.set_stats_interval(Some(Duration::from_secs(3)));
        }
        let mut rtc = config.build(Instant::now());
        let stop = Arc::new(AtomicBool::new(false));
        let mut sockets = Vec::new();
        let mut candidates = Vec::new();
        for ip in addresses(loopback) {
            let Ok(socket) = UdpSocket::bind((ip, 0)) else { continue };
            let local = socket.local_addr().map_err(text)?;
            let Ok(candidate) = Candidate::host(local, "udp") else { continue };
            candidates.extend(rtc.add_local_candidate(candidate).map(|c| c.to_sdp_string()));
            listen(socket.try_clone().map_err(text)?, local, commands.clone(), stop.clone());
            sockets.push((local, socket));
        }
        if sockets.is_empty() {
            return Err("no network address to connect from".into());
        }
        let state = State { candidates, rtc, sockets, notify: Box::new(notify), channels: Vec::new(), waiting: Vec::new(), tracks: Vec::new(), new_tracks: Vec::new(), streams: Vec::new(), kinds: Vec::new(), seen: Vec::new(), heard: Default::default(), pending: None, offered: None, negotiated: false, sctp: false };
        let thread = thread::spawn(move || {
            state.run(inbox);
            stop.store(true, Ordering::Relaxed);
        });
        Ok(Peer { commands, thread: Some(thread) })
    }

    fn ask<T>(&self, command: impl FnOnce(Reply<T>) -> Command) -> Result<T, String> {
        let (reply, answer) = mpsc::channel();
        self.commands.send(command(reply)).map_err(|_| "the connection is closed".to_string())?;
        answer.recv().map_err(|_| "the connection is closed".to_string())?
    }

    /// The offer (SDP) for the channels and tracks asked for so far; at least one is needed.
    pub fn offer(&self) -> Result<String, String> {
        self.ask(Command::Offer)
    }

    /// Takes the other side's offer, gives the answer to send back.
    pub fn accept(&self, offer: &str) -> Result<String, String> {
        self.ask(|r| Command::Accept(offer.into(), r))
    }

    /// Takes the other side's answer to our [`Peer::offer`].
    pub fn answer(&self, answer: &str) -> Result<(), String> {
        self.ask(|r| Command::Answer(answer.into(), r))
    }

    /// A candidate the other side sent apart from its description.
    pub fn candidate(&self, candidate: &str) -> Result<(), String> {
        self.ask(|r| Command::Candidate(candidate.into(), r))
    }

    pub fn channel(&self, label: &str) -> Result<u32, String> {
        self.channel_with(ChannelConfig { label: label.into(), ..Default::default() })
    }

    pub fn channel_with(&self, config: ChannelConfig) -> Result<u32, String> {
        self.ask(|r| Command::Channel(config, r))
    }

    pub fn close_channel(&self, channel: u32) {
        let _ = self.commands.send(Command::CloseChannel(channel));
    }

    pub fn send(&self, channel: u32, binary: bool, data: &[u8]) {
        let _ = self.commands.send(Command::Send { channel, binary, data: data.to_vec() });
    }

    /// A sound track to send (and hear back on). It is in the next offer. `stream`: the name of the page's stream it
    /// belongs to, told to the other side.
    pub fn audio_track(&self, stream: Option<&str>) -> Result<u32, String> {
        self.ask(|r| Command::Track(MediaKind::Audio, stream.map(Into::into), r))
    }

    /// As [`Peer::audio_track`], for pictures.
    pub fn video_track(&self, stream: Option<&str>) -> Result<u32, String> {
        self.ask(|r| Command::Track(MediaKind::Video, stream.map(Into::into), r))
    }

    /// The track's `mid` in the descriptions: known once it is in an offer, or for the tracks of an offer taken.
    pub fn track_mid(&self, track: u32) -> Result<String, String> {
        self.ask(|r| Command::TrackMid(track, r))
    }

    /// One Opus or VP8 frame, as the track is; `time` at 48 kHz for sound (a 20 ms frame is 960 after the one
    /// before), at 90 kHz for pictures. Dropped while the track is not agreed or the connection not made.
    pub fn write(&self, track: u32, time: u64, data: &[u8]) {
        let _ = self.commands.send(Command::Frame { track, time, data: data.to_vec() });
    }
}

impl Drop for Peer {
    fn drop(&mut self) {
        let _ = self.commands.send(Command::Close);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

fn text(e: impl std::fmt::Display) -> String {
    e.to_string()
}

fn addresses(loopback: bool) -> Vec<IpAddr> {
    let found = if_addrs::get_if_addrs().unwrap_or_default();
    // (link-local IPv6 needs a scope that a candidate cannot carry)
    let usable = |ip: &IpAddr| match ip {
        IpAddr::V4(v4) => !v4.is_link_local(),
        IpAddr::V6(v6) => v6.segments()[0] & 0xffc0 != 0xfe80,
    };
    found.iter().filter(|i| if i.is_loopback() { loopback && i.ip().is_ipv4() } else { usable(&i.ip()) }).map(|i| i.ip()).collect()
}

fn listen(socket: UdpSocket, local: SocketAddr, to: Sender<Command>, stop: Arc<AtomicBool>) {
    thread::spawn(move || {
        let _ = socket.set_read_timeout(Some(Duration::from_millis(200)));
        let mut buffer = [0u8; 2048];
        while !stop.load(Ordering::Relaxed) {
            match socket.recv_from(&mut buffer) {
                Ok((n, source)) => {
                    if to.send(Command::Packet { local, source, data: buffer[..n].to_vec() }).is_err() {
                        return;
                    }
                }
                Err(e) if matches!(e.kind(), ErrorKind::WouldBlock | ErrorKind::TimedOut | ErrorKind::Interrupted) => {}
                // (an ICMP "unreachable" for an earlier packet lands here too)
                Err(_) => thread::sleep(Duration::from_millis(20)),
            }
        }
    });
}

struct State {
    rtc: Rtc,
    sockets: Vec<(SocketAddr, UdpSocket)>,
    notify: Box<dyn FnMut(Notice) + Send>,
    /// Our channel number is the index; `None` until str0m has the channel.
    channels: Vec<Option<ChannelId>>,
    /// Channels asked for before the first offer, with their numbers.
    waiting: Vec<(u32, ChannelConfig)>,
    /// Our track number is the index; `None` until it is in an offer.
    tracks: Vec<Option<Mid>>,
    /// Tracks of ours not yet agreed on.
    new_tracks: Vec<u32>,
    /// The stream names of our tracks, by number.
    streams: Vec<Option<String>>,
    /// The kinds of our tracks not yet offered.
    kinds: Vec<MediaKind>,
    /// Video tracks a first picture has come on.
    seen: Vec<Mid>,
    /// Frames and bytes by track, for the log.
    heard: std::collections::HashMap<usize, (u64, usize)>,
    /// Ours, not yet told.
    candidates: Vec<String>,
    pending: Option<SdpPendingOffer>,
    negotiated: bool,
    /// The descriptions agreed on have data channels.
    sctp: bool,
    /// The offer already made, while nothing was added: asked again, it is the same one.
    offered: Option<String>,
}

impl State {
    fn run(mut self, inbox: Receiver<Command>) {
        loop {
            // str0m wants everything drained after each change
            let deadline = loop {
                match self.rtc.poll_output() {
                    Ok(Output::Timeout(at)) => break at,
                    Ok(Output::Transmit(t)) => {
                        if let Some((_, socket)) = self.sockets.iter().find(|(a, _)| *a == t.source) {
                            let _ = socket.send_to(&t.contents, t.destination);
                        }
                    }
                    Ok(Output::Event(event)) => self.event(event),
                    Err(e) => {
                        log!("failed: {e}");
                        return (self.notify)(Notice::Failed(text(e)));
                    }
                }
            };
            if !self.rtc.is_alive() {
                return;
            }
            let wait = deadline.saturating_duration_since(Instant::now()).max(Duration::from_millis(1));
            let result = match inbox.recv_timeout(wait) {
                Ok(Command::Close) | Err(mpsc::RecvTimeoutError::Disconnected) => return,
                Ok(command) => self.command(command),
                Err(mpsc::RecvTimeoutError::Timeout) => self.rtc.handle_input(Input::Timeout(Instant::now())).map_err(text),
            };
            if let Err(e) = result {
                log!("failed: {e}");
                return (self.notify)(Notice::Failed(e));
            }
        }
    }

    /// An error here ends the connection; errors in what the page asked for go back to it instead.
    fn command(&mut self, command: Command) -> Result<(), String> {
        match command {
            Command::Packet { local, source, data } => {
                // what does not parse is not ours: dropped
                let Ok(contents) = data.as_slice().try_into() else { return Ok(()) };
                let input = Input::Receive(Instant::now(), Receive { proto: Protocol::Udp, source, destination: local, contents });
                self.rtc.handle_input(input).map_err(text)?;
            }
            Command::Offer(reply) => {
                let offer = self.offer();
                match &offer {
                    Ok(sdp) => log!("offer made:\n{sdp}"),
                    Err(e) => log!("no offer: {e}"),
                }
                let made = offer.is_ok();
                // (before the answer: whoever waits for it then has them queued ahead of what it does next)
                if made {
                    self.tell_candidates();
                }
                drop(reply.send(offer));
            }
            Command::Accept(offer, reply) => {
                let answer = SdpOffer::from_sdp_string(&offer).map_err(text).and_then(|o| self.rtc.sdp_api().accept_offer(o).map_err(text));
                match &answer {
                    Ok(_) => log!("their offer taken"),
                    Err(e) => log!("their offer refused: {e}\n{offer}"),
                }
                let made = answer.is_ok();
                if made {
                    self.tracks_of(&offer);
                    self.sctp |= offer.contains("m=application");
                }
                self.negotiated |= made;
                if made {
                    self.tell_candidates();
                }
                drop(reply.send(answer.map(|a| a.to_sdp_string())));
            }
            Command::Answer(answer, reply) => {
                let taken = self.answer(&answer);
                match &taken {
                    Ok(()) => log!("their answer taken"),
                    Err(e) => log!("their answer refused: {e}\n{answer}"),
                }
                drop(reply.send(taken));
            }
            Command::Candidate(candidate, reply) => {
                let added = Candidate::from_sdp_string(&candidate).map_err(text).map(|c| self.rtc.add_remote_candidate(c));
                log!("their candidate {candidate}: {added:?}");
                drop(reply.send(added));
            }
            Command::Channel(config, reply) => {
                let number = self.channels.len() as u32;
                self.channels.push(None);
                if self.negotiated {
                    self.open_in_band(number, config);
                } else {
                    self.offered = None;
                    self.waiting.push((number, config));
                }
                drop(reply.send(Ok(number)));
            }
            Command::CloseChannel(channel) => {
                self.waiting.retain(|w| w.0 != channel);
                if let Some(id) = self.channels.get(channel as usize).copied().flatten() {
                    self.rtc.direct_api().close_data_channel(id);
                }
            }
            Command::Send { channel, binary, data } => {
                let id = self.channels.get(channel as usize).copied().flatten();
                if let Some(mut open) = id.and_then(|id| self.rtc.channel(id)) {
                    open.write(binary, &data).map_err(text)?;
                }
            }
            Command::Track(kind, stream, reply) => {
                let number = self.tracks.len() as u32;
                self.tracks.push(None);
                self.streams.push(stream);
                self.kinds.resize(number as usize, MediaKind::Audio);
                self.kinds.push(kind);
                self.new_tracks.push(number);
                self.offered = None;
                drop(reply.send(Ok(number)));
            }
            Command::TrackMid(track, reply) => {
                let mid = self.tracks.get(track as usize).copied().flatten();
                drop(reply.send(mid.map(|m| m.to_string()).ok_or("no such track yet".into())));
            }
            Command::Frame { track, time, data } => self.write(track, time, data)?,
            Command::Close => {}
        }
        Ok(())
    }

    fn offer(&mut self) -> Result<String, String> {
        if let Some(offer) = &self.offered {
            return Ok(offer.clone());
        }
        let mut change = self.rtc.sdp_api();
        for (number, config) in &self.waiting {
            self.channels[*number as usize] = Some(change.add_channel_with_config(config.clone()));
        }
        for number in &self.new_tracks {
            let stream = self.streams[*number as usize].clone();
            let track = stream.is_some().then(|| format!("track{number}"));
            self.tracks[*number as usize] = Some(change.add_media(self.kinds[*number as usize], Direction::SendRecv, stream, track, None));
        }
        let (offer, pending) = change.apply().ok_or("nothing to offer: make a channel or a track first")?;
        self.pending = Some(pending);
        let offer = offer.to_sdp_string();
        self.offered = Some(offer.clone());
        Ok(offer)
    }

    fn answer(&mut self, answer_text: &str) -> Result<(), String> {
        let answer = SdpAnswer::from_sdp_string(answer_text).map_err(text)?;
        let Some(pending) = self.pending.take() else {
            // The page may offer again with nothing new (Meet does, once connected), for which str0m has no offer to
            // wait on: the other side's answer to it changes nothing here.
            if self.negotiated {
                log!("an answer to an unchanged offer");
                return Ok(());
            }
            return Err("no offer is waiting for an answer".into());
        };
        self.rtc.sdp_api().accept_answer(pending, answer).map_err(text)?;
        self.negotiated = true;
        self.sctp |= answer_text.contains("m=application");
        self.offered = None;
        // what was made while the offer was on its way: channels open on the connection there is now, tracks wait for
        // the next offer
        self.new_tracks.retain(|n| self.tracks[*n as usize].is_none());
        let waiting = std::mem::take(&mut self.waiting);
        for (number, config) in waiting {
            if self.channels[number as usize].is_none() {
                self.open_in_band(number, config);
            }
        }
        Ok(())
    }

    /// A channel of a connection already agreed on. With SCTP there it is made directly: str0m drops an offer that
    /// waits for its answer as soon as the descriptions are touched (even for a change with nothing to offer).
    fn open_in_band(&mut self, number: u32, config: ChannelConfig) {
        if self.sctp {
            self.channels[number as usize] = Some(self.rtc.direct_api().create_data_channel(config));
        } else if self.pending.is_some() {
            self.waiting.push((number, config));
        } else {
            // the first channel of a connection made without any needs an offer
            let mut change = self.rtc.sdp_api();
            self.channels[number as usize] = Some(change.add_channel_with_config(config));
            if let Some((offer, pending)) = change.apply() {
                self.offered = Some(offer.to_sdp_string());
                self.pending = Some(pending);
            }
        }
    }

    /// Numbers for the tracks of the other side's offer, at once: str0m tells of them only when connected.
    fn tracks_of(&mut self, offer: &str) {
        let mut media = false;
        for line in offer.lines() {
            let line = line.trim_end();
            if line.starts_with("m=") {
                media = line.starts_with("m=audio ") || line.starts_with("m=video ");
            } else if let Some(mid) = line.strip_prefix("a=mid:").filter(|_| media) {
                let mid = Mid::from(mid);
                if !self.tracks.contains(&Some(mid)) {
                    self.tracks.push(Some(mid));
                    self.streams.push(None);
                }
            }
        }
    }

    fn write(&mut self, track: u32, time: u64, data: Vec<u8>) -> Result<(), String> {
        let Some(mid) = self.tracks.get(track as usize).copied().flatten() else { return Ok(()) };
        let Some(writer) = self.rtc.writer(mid) else { return Ok(()) };
        let found = writer.payload_params().find_map(|p| match p.spec().codec {
            Codec::Opus => Some((p.pt(), Frequency::FORTY_EIGHT_KHZ)),
            Codec::Vp8 => Some((p.pt(), Frequency::NINETY_KHZ)),
            _ => None,
        });
        let Some((pt, rate)) = found else { return Ok(()) };
        writer.write(pt, Instant::now(), MediaTime::new(time, rate), data).map_err(text)
    }

    fn tell_candidates(&mut self) {
        for candidate in std::mem::take(&mut self.candidates) {
            (self.notify)(Notice::Candidate(candidate));
        }
    }

    fn number(&mut self, id: ChannelId) -> u32 {
        let found = self.channels.iter().position(|c| *c == Some(id));
        found.unwrap_or_else(|| {
            self.channels.push(Some(id));
            self.channels.len() - 1
        }) as u32
    }

    fn event(&mut self, event: Event) {
        match &event {
            Event::Connected => log!("connected"),
            Event::IceConnectionStateChange(s) => log!("ice {s:?}"),
            Event::MediaAdded(m) => log!("track {} {:?}", m.mid, m.kind),
            Event::ChannelOpen(_, label) => log!("channel {label:?} open"),
            Event::PeerStats(s) => log!("received {} bytes, {} of them media", s.peer_bytes_rx, s.bytes_rx),
            Event::MediaIngressStats(s) => log!("receiving {} {:?}: {} packets, {} bytes", s.mid, s.rid, s.packets, s.bytes),
            _ => {}
        }
        let notice = match event {
            Event::Connected => Notice::Connected,
            Event::IceConnectionStateChange(IceConnectionState::Disconnected) => Notice::Disconnected,
            Event::ChannelOpen(id, label) => Notice::ChannelOpen { channel: self.number(id), label },
            Event::ChannelData(d) => Notice::Data { channel: self.number(d.id), binary: d.binary, data: d.data },
            Event::ChannelClose(id) => Notice::ChannelClosed { channel: self.number(id) },
            Event::MediaAdded(m) if !self.tracks.contains(&Some(m.mid)) => {
                self.tracks.push(Some(m.mid));
                self.streams.push(None);
                Notice::Track { track: self.tracks.len() as u32 - 1 }
            }
            // (already numbered when the offer was taken: still told, once)
            Event::MediaAdded(m) => {
                let Some(track) = self.tracks.iter().position(|t| *t == Some(m.mid)) else { return };
                Notice::Track { track: track as u32 }
            }
            Event::MediaData(d) if matches!(d.params.spec().codec, Codec::Opus | Codec::Vp8) => {
                let Some(track) = self.tracks.iter().position(|t| *t == Some(d.mid)) else { return };
                // pictures build on the ones before: after a gap, and at the start, a whole one is asked for
                if d.params.spec().codec == Codec::Vp8 && (!d.contiguous || !self.seen.contains(&d.mid)) {
                    self.seen.push(d.mid);
                    self.seen.dedup();
                    if let Some(mut writer) = self.rtc.writer(d.mid) {
                        let _ = writer.request_keyframe(d.rid, KeyframeRequestKind::Pli);
                    }
                }
                // how much arrives, now and then (a silent Opus frame is a few bytes, speech some tens)
                let count = self.heard.entry(track).or_default();
                count.0 += 1;
                count.1 += d.data.len();
                if count.0 == 1 || count.0 % 250 == 0 {
                    log!("track {track} {:?}: {} frames, {} bytes a frame lately", d.params.spec().codec, count.0, count.1 / if count.0 == 1 { 1 } else { 250 });
                    count.1 = 0;
                }
                Notice::Frame { track: track as u32, time: d.time.numer(), data: d.data.to_vec() }
            }
            Event::KeyframeRequest(r) => {
                let Some(track) = self.tracks.iter().position(|t| *t == Some(r.mid)) else { return };
                Notice::KeyframeWanted { track: track as u32 }
            }
            _ => return,
        };
        (self.notify)(notice);
    }
}
