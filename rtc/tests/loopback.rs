//! Two peers on this computer: offer, answer, a data channel, a message each way.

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
