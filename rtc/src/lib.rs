//! One [`Peer`] is one `RTCPeerConnection`: a thread that owns the str0m state, a UDP socket for every local address
//! and a thread reading each. str0m does no I/O of its own. No STUN or TURN yet (host candidates only), no media.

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
    /// An address of ours, told once our description is made (it is in the description too).
    Candidate(String),
    /// The connection is over for good (an error in the protocol).
    Failed(String),
}

type Reply<T> = Sender<Result<T, String>>;

enum Command {
    Packet { local: SocketAddr, source: SocketAddr, data: Vec<u8> },
    Offer(Reply<String>),
    Accept(String, Reply<String>),
    Answer(String, Reply<()>),
    Candidate(String, Reply<()>),
    Channel(ChannelConfig, Reply<u32>),
    CloseChannel(u32),
    Send { channel: u32, binary: bool, data: Vec<u8> },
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
        let mut rtc = Rtc::new(Instant::now());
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
        let state = State { candidates, rtc, sockets, notify: Box::new(notify), channels: Vec::new(), waiting: Vec::new(), pending: None, offered: None, negotiated: false };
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

    /// The offer (SDP) for the channels asked for so far. At least one is needed (there is no media yet).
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
    /// Ours, not yet told.
    candidates: Vec<String>,
    pending: Option<SdpPendingOffer>,
    negotiated: bool,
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
                    Err(e) => return (self.notify)(Notice::Failed(text(e))),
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
                let made = offer.is_ok();
                drop(reply.send(offer));
                if made {
                    self.tell_candidates();
                }
            }
            Command::Accept(offer, reply) => {
                let answer = SdpOffer::from_sdp_string(&offer).map_err(text).and_then(|o| self.rtc.sdp_api().accept_offer(o).map_err(text));
                let made = answer.is_ok();
                self.negotiated |= made;
                drop(reply.send(answer.map(|a| a.to_sdp_string())));
                if made {
                    self.tell_candidates();
                }
            }
            Command::Answer(answer, reply) => drop(reply.send(self.answer(&answer))),
            Command::Candidate(candidate, reply) => {
                let added = Candidate::from_sdp_string(&candidate).map_err(text).map(|c| self.rtc.add_remote_candidate(c));
                drop(reply.send(added));
            }
            Command::Channel(config, reply) => {
                let number = self.channels.len() as u32;
                self.offered = None;
                if self.negotiated {
                    let mut change = self.rtc.sdp_api();
                    let id = change.add_channel_with_config(config);
                    // the first channel of a connection made without any needs a new offer
                    self.pending = change.apply().map(|(_, pending)| pending);
                    self.channels.push(Some(id));
                } else {
                    self.channels.push(None);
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
        let (offer, pending) = change.apply().ok_or("nothing to offer: make a channel first")?;
        self.pending = Some(pending);
        let offer = offer.to_sdp_string();
        self.offered = Some(offer.clone());
        Ok(offer)
    }

    fn answer(&mut self, answer: &str) -> Result<(), String> {
        let answer = SdpAnswer::from_sdp_string(answer).map_err(text)?;
        let pending = self.pending.take().ok_or("no offer is waiting for an answer")?;
        self.rtc.sdp_api().accept_answer(pending, answer).map_err(text)?;
        self.negotiated = true;
        self.offered = None;
        self.waiting.clear();
        Ok(())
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
        let notice = match event {
            Event::Connected => Notice::Connected,
            Event::IceConnectionStateChange(IceConnectionState::Disconnected) => Notice::Disconnected,
            Event::ChannelOpen(id, label) => Notice::ChannelOpen { channel: self.number(id), label },
            Event::ChannelData(d) => Notice::Data { channel: self.number(d.id), binary: d.binary, data: d.data },
            Event::ChannelClose(id) => Notice::ChannelClosed { channel: self.number(id) },
            _ => return,
        };
        (self.notify)(notice);
    }
}
