//! Two peers on this computer: offer, answer, a data channel, a message each way; a sound track, a frame each way.

use std::sync::mpsc::{self, Receiver};
use std::time::Duration;

use memrium_web_rtc::{Notice, Peer};

fn peer() -> (Peer, Receiver<Notice>) {
    let (tx, rx) = mpsc::channel();
    let peer = Peer::new(true, move |n| drop(tx.send(n))).unwrap();
    (peer, rx)
}

fn wait<T>(notices: &Receiver<Notice>, mut want: impl FnMut(Notice) -> Option<T>) -> T {
    loop {
        let notice = notices.recv_timeout(Duration::from_secs(15)).expect("nothing came");
        assert!(!matches!(notice, Notice::Failed(_)), "{notice:?}");
        if let Some(found) = want(notice) {
            return found;
        }
    }
}

#[test]
fn data_channel_both_ways() {
    let (a, from_a) = peer();
    let (b, from_b) = peer();
    let channel = a.channel("chat").unwrap();
    let offer = a.offer().unwrap();
    let answer = b.accept(&offer).unwrap();
    a.answer(&answer).unwrap();

    let open = |n| match n {
        Notice::ChannelOpen { channel, label } => Some((channel, label)),
        _ => None,
    };
    assert_eq!(wait(&from_a, open), (channel, "chat".to_string()));
    let (theirs, label) = wait(&from_b, open);
    assert_eq!(label, "chat");

    let data = |n| match n {
        Notice::Data { binary, data, .. } => Some((binary, data)),
        _ => None,
    };
    a.send(channel, false, b"hello");
    assert_eq!(wait(&from_b, data), (false, b"hello".to_vec()));
    b.send(theirs, true, &[1, 2, 3]);
    assert_eq!(wait(&from_a, data), (true, vec![1, 2, 3]));
}

#[test]
fn wrong_input_is_an_answer_not_a_crash() {
    let (a, _notices) = peer();
    assert!(a.offer().is_err(), "no channel yet");
    assert!(a.accept("nonsense").is_err());
    assert!(a.answer("nonsense").is_err());
    assert!(a.candidate("nonsense").is_err());
}

#[test]
fn candidates_are_told_and_a_channel_closes() {
    let (a, from_a) = peer();
    let (b, from_b) = peer();
    let channel = a.channel("gone").unwrap();
    let answer = b.accept(&a.offer().unwrap()).unwrap();
    let candidate = wait(&from_a, |n| match n {
        Notice::Candidate(c) => Some(c),
        _ => None,
    });
    assert!(candidate.starts_with("candidate:"), "{candidate}");
    a.answer(&answer).unwrap();
    wait(&from_b, |n| matches!(n, Notice::ChannelOpen { .. }).then_some(()));
    wait(&from_a, |n| matches!(n, Notice::ChannelOpen { .. }).then_some(()));
    a.close_channel(channel);
    wait(&from_b, |n| matches!(n, Notice::ChannelClosed { .. }).then_some(()));
}

#[test]
fn sound_both_ways() {
    let (a, from_a) = peer();
    let (b, from_b) = peer();
    let ours = a.audio_track(Some("talk")).unwrap();
    let offer = a.offer().unwrap();
    let mid = a.track_mid(ours).unwrap();
    assert!(offer.contains(&format!("a=mid:{mid}")) && offer.contains("a=msid:talk"), "{offer}");
    assert!(offer.contains("m=audio") && offer.contains("opus/48000"), "{offer}");
    a.answer(&b.accept(&offer).unwrap()).unwrap();
    assert_eq!(b.track_mid(0).unwrap(), mid);
    // (told when the connection is up, not when the offer is taken)
    let theirs = wait(&from_b, |n| match n {
        Notice::Track { track } => Some(track),
        _ => None,
    });

    // (str0m takes the bytes as they are: they need not be real Opus here)
    // frames go until both have heard one: those written before a side is connected are dropped
    let heard = |notices: &Receiver<Notice>| {
        notices.try_iter().find_map(|n| match n {
            Notice::Frame { track, time, data } => Some((track, time, data)),
            _ => None,
        })
    };
    let (mut at_a, mut at_b) = (None, None);
    for i in 0..500u64 {
        a.write(ours, i * 960, &[0x78, i as u8]);
        b.write(theirs, i * 960, &[0x78, i as u8]);
        std::thread::sleep(Duration::from_millis(20));
        at_a = at_a.or_else(|| heard(&from_a));
        at_b = at_b.or_else(|| heard(&from_b));
        if at_a.is_some() && at_b.is_some() {
            break;
        }
    }
    let (track, time, data) = at_b.expect("b heard nothing");
    assert_eq!((track, time % 960, data[0]), (theirs, 0, 0x78));
    assert_eq!(at_a.expect("a heard nothing").0, ours);
}

#[test]
fn pictures_arrive_and_a_keyframe_is_asked_for() {
    let (a, from_a) = peer();
    let (b, from_b) = peer();
    let ours = a.video_track(None).unwrap();
    let offer = a.offer().unwrap();
    assert!(offer.contains("m=video") && offer.contains("VP8/90000"), "{offer}");
    a.answer(&b.accept(&offer).unwrap()).unwrap();
    // (a keyframe's first bytes; larger than one datagram)
    let mut picture = vec![0x10, 0x02, 0x00, 0x9d, 0x01, 0x2a, 0x40, 0x01, 0xf0, 0x00];
    picture.resize(5000, 7);
    let (mut arrived, mut asked) = (false, false);
    for i in 0..500u64 {
        a.write(ours, i * 3000, &picture);
        std::thread::sleep(Duration::from_millis(20));
        arrived |= from_b.try_iter().any(|n| matches!(&n, Notice::Frame { data, .. } if *data == picture));
        asked |= from_a.try_iter().any(|n| n == Notice::KeyframeWanted { track: ours });
        if arrived && asked {
            break;
        }
    }
    assert!(arrived && asked, "arrived {arrived}, asked {asked}");
}

/// What a page does while its offer is on the way: more channels and tracks. The answer must still be taken.
#[test]
fn things_made_while_an_offer_waits() {
    let (a, from_a) = peer();
    let (b, from_b) = peer();
    // before the first answer: a channel that the first offer does not have
    let first = a.channel("first").unwrap();
    let answer = b.accept(&a.offer().unwrap()).unwrap();
    let early = a.channel("early").unwrap();
    a.answer(&answer).unwrap();
    // while a second offer waits: one more channel and one more track
    let one = a.audio_track(None).unwrap();
    let answer = b.accept(&a.offer().unwrap()).unwrap();
    let late = a.channel("late").unwrap();
    let two = a.audio_track(None).unwrap();
    a.answer(&answer).unwrap();

    let mut open = Vec::new();
    while open.len() < 3 {
        open.push(wait(&from_a, |n| match n {
            Notice::ChannelOpen { channel, .. } => Some(channel),
            _ => None,
        }));
    }
    open.sort();
    assert_eq!(open, vec![first, early, late]);
    // an answer again (to a page's unchanged offer) is no error
    a.answer(&answer).unwrap();
    // the track added meanwhile is in the next offer
    let third = a.offer().unwrap();
    assert_eq!(third.matches("m=audio").count(), 2, "{third}");
    a.answer(&b.accept(&third).unwrap()).unwrap();
    assert_ne!(a.track_mid(one).unwrap(), a.track_mid(two).unwrap());
    drop(from_b);
}

/// Offered more than the engine decodes, the other side picks it and no picture is ever shown.
#[test]
fn only_what_is_decoded_is_offered() {
    let (a, _told) = peer();
    a.video_track(None).unwrap();
    let offer = a.offer().unwrap();
    assert!(offer.contains("VP8/90000"), "{offer}");
    for other in ["VP9/", "H264/", "H265/", "AV1/"] {
        assert!(!offer.contains(other), "{other} offered:\n{offer}");
    }
}
