//! Passwords of sites: kept in the desktop's wallet (one item for a site and a name, per profile of the browser),
//! filled into sign-in forms, offered to be saved after signing in. All talk with the wallet is on a thread of its own.

use crate::import::{Source, Taken};
use crate::wallet::{Item, Wallet};
use crate::Web;
use chebrium::app::{Host, Waker};
use chebrium::draw::Align;
use chebrium::i18n::{tr, trf};
use chebrium::ui::Ui;
use chebrium::widgets::fit;
use serde::Deserialize;
use std::collections::HashMap;
use std::sync::mpsc;
use zbus::zvariant::OwnedObjectPath;

const SCHEMA: &str = "ua.memrium.web.Password";
const NEVER: &str = "ua.memrium.web.NeverPassword";

/// A saved sign-in, without its password.
#[derive(Clone, Debug)]
pub struct Login {
    pub item: OwnedObjectPath,
    pub origin: String,
    pub user: String,
}

/// What passwords.js says of a form.
#[derive(Deserialize)]
struct Form {
    kind: String,
    origin: String,
    #[serde(default)]
    user: String,
    #[serde(default)]
    password: String,
}

enum Job {
    List,
    /// a page has a sign-in form: fill it, with the one chosen or the newest
    Fill { tab: u32, origin: String, item: Option<OwnedObjectPath> },
    Check { origin: String, user: String, password: String },
    Save { origin: String, user: String, password: String },
    Never(String),
    Delete(OwnedObjectPath),
    Copy(OwnedObjectPath),
    Import(Source),
}

enum Reply {
    Index(Vec<Login>),
    Fill { tab: u32, origin: String, what: String },
    Offer(Offer),
    Copy(String),
    Imported { taken: Box<Taken>, saved: usize },
    Failed(String),
}

/// A password that could be saved.
pub struct Offer {
    origin: String,
    user: String,
    password: String,
    /// one is saved for this name, and it is another
    update: bool,
}

#[derive(Default)]
pub struct Passwords {
    pub waker: Option<Waker>,
    worker: Option<(mpsc::Sender<Job>, mpsc::Receiver<Reply>)>,
    /// the saved sign-ins, once asked for
    pub index: Vec<Login>,
    pub listed: bool,
    offer: Option<Offer>,
    /// the tab with a form and the site it is of, where there are several names to choose between
    choose: Option<(u32, String)>,
    /// the name typed on the page before the password's, by tab: (origin, name)
    names: HashMap<u32, (String, String)>,
    /// the profiles of other browsers that could be brought over, looked for once
    pub sources: Option<Vec<Source>>,
    pub importing: bool,
    /// how the last import or call to the wallet went
    pub status: String,
    card: Option<[f32; 4]>,
}

impl Passwords {
    fn send(&mut self, job: Job) {
        // (none in tests)
        let Some(waker) = self.waker.clone() else { return };
        let (to, _) = self.worker.get_or_insert_with(|| {
            let (say, jobs) = mpsc::channel();
            let (answer, heard) = mpsc::channel();
            let profile = crate::engine::profile_name().unwrap_or("").to_string();
            std::thread::spawn(move || work(&profile, jobs, answer, waker));
            (say, heard)
        });
        let _ = to.send(job);
    }

    /// The list is wanted (the settings show it).
    pub fn want_list(&mut self) {
        if !self.listed {
            self.listed = true;
            self.send(Job::List);
        }
    }

    pub fn delete(&mut self, item: OwnedObjectPath) {
        self.send(Job::Delete(item));
    }

    pub fn copy(&mut self, item: OwnedObjectPath) {
        self.send(Job::Copy(item));
    }

    pub fn import(&mut self, source: Source) {
        if !self.importing {
            self.importing = true;
            self.status = tr("Importing… the wallet may ask to be opened.").into_owned();
            self.send(Job::Import(source));
        }
    }

    pub fn over(&self, p: [f32; 2]) -> bool {
        self.card.is_some_and(|r| p[0] >= r[0] && p[1] >= r[1] && p[0] < r[0] + r[2] && p[1] < r[1] + r[3])
    }
}

fn saved(wallet: &Wallet, profile: &str) -> zbus::Result<Vec<Item>> {
    wallet.search(&[("xdg:schema", SCHEMA), ("profile", profile)])
}

fn of_site(wallet: &Wallet, profile: &str, origin: &str) -> zbus::Result<Vec<Item>> {
    let mut all = wallet.search(&[("xdg:schema", SCHEMA), ("profile", profile), ("origin", origin)])?;
    // (the newest saved last has the greatest number)
    all.sort_by_key(|i| std::cmp::Reverse(i.path.as_str().rsplit('/').next().and_then(|n| n.parse::<u64>().ok())));
    Ok(all)
}

fn keep(wallet: &Wallet, profile: &str, origin: &str, user: &str, password: &str) -> zbus::Result<()> {
    let label = format!("Memrium Web: {user} @ {origin}");
    wallet.keep(&label, &[("xdg:schema", SCHEMA), ("profile", profile), ("origin", origin), ("username", user)], password.as_bytes())
}

fn index(wallet: &Wallet, profile: &str) -> zbus::Result<Reply> {
    let mut all: Vec<Login> = saved(wallet, profile)?.into_iter().map(|mut i| Login { item: i.path, origin: i.attributes.remove("origin").unwrap_or_default(), user: i.attributes.remove("username").unwrap_or_default() }).collect();
    all.sort_by(|a, b| (site_name(&a.origin), &a.user).cmp(&(site_name(&b.origin), &b.user)));
    Ok(Reply::Index(all))
}

fn site_name(origin: &str) -> &str {
    let host = origin.split_once("://").map_or(origin, |o| o.1);
    host.strip_prefix("www.").unwrap_or(host)
}

fn one(wallet: &Wallet, profile: &str, job: Job, answer: &mpsc::Sender<Reply>) -> zbus::Result<()> {
    match job {
        Job::List => drop(answer.send(index(wallet, profile)?)),
        Job::Fill { tab, origin, item } => {
            let chosen = item.is_some();
            let all = of_site(wallet, profile, &origin)?;
            let Some(found) = all.iter().find(|i| item.as_ref().is_none_or(|p| *p == i.path)) else { return Ok(()) };
            let password = String::from_utf8_lossy(&wallet.secret(&found.path)?).into_owned();
            let user = found.attributes.get("username").cloned().unwrap_or_default();
            let what = serde_json::json!({ "origin": origin, "user": user, "password": password, "chosen": chosen }).to_string();
            let _ = answer.send(index(wallet, profile)?);
            let _ = answer.send(Reply::Fill { tab, origin, what });
        }
        Job::Check { origin, user, password } => {
            if !wallet.search(&[("xdg:schema", NEVER), ("profile", profile), ("origin", &origin)])?.is_empty() {
                return Ok(());
            }
            let all = of_site(wallet, profile, &origin)?;
            let known = all.iter().find(|i| i.attributes.get("username").is_some_and(|u| *u == user));
            let update = known.is_some();
            if let Some(known) = known {
                if wallet.secret(&known.path)? == password.as_bytes() {
                    return Ok(());
                }
            }
            let _ = answer.send(Reply::Offer(Offer { origin, user, password, update }));
        }
        Job::Save { origin, user, password } => {
            keep(wallet, profile, &origin, &user, &password)?;
            let _ = answer.send(index(wallet, profile)?);
        }
        Job::Never(origin) => wallet.keep(&format!("Memrium Web: never for {origin}"), &[("xdg:schema", NEVER), ("profile", profile), ("origin", &origin)], b"-")?,
        Job::Delete(item) => {
            wallet.delete(&item)?;
            let _ = answer.send(index(wallet, profile)?);
        }
        Job::Copy(item) => drop(answer.send(Reply::Copy(String::from_utf8_lossy(&wallet.secret(&item)?).into_owned()))),
        Job::Import(_) => {}
    }
    Ok(())
}

/// Reads the other browser's profile and puts its passwords into the wallet; ours are not written over.
fn import(wallet: Option<&Wallet>, profile: &str, source: &Source, answer: &mpsc::Sender<Reply>) {
    let mut taken = match crate::import::read(source, wallet, memrium_web_core::now()) {
        Ok(t) => t,
        Err(why) => return drop(answer.send(Reply::Failed(why))),
    };
    let logins = std::mem::take(&mut taken.logins);
    let mut added = 0;
    if let Some(wallet) = wallet {
        match saved(wallet, profile) {
            Ok(have) => {
                for (origin, user, password) in &logins {
                    let known = have.iter().any(|i| i.attributes.get("origin") == Some(origin) && i.attributes.get("username") == Some(user));
                    if !known && keep(wallet, profile, origin, user, password).is_ok() {
                        added += 1;
                    }
                }
            }
            Err(e) => eprintln!("memrium_web: import: wallet: {e}"),
        }
        if let Ok(list) = index(wallet, profile) {
            let _ = answer.send(list);
        }
    }
    let _ = answer.send(Reply::Imported { taken: Box::new(taken), saved: added });
}

fn work(profile: &str, jobs: mpsc::Receiver<Job>, answer: mpsc::Sender<Reply>, waker: Waker) {
    let mut wallet: Option<Wallet> = None;
    for job in jobs {
        if wallet.is_none() {
            wallet = Wallet::open().map_err(|e| eprintln!("memrium_web: no wallet: {e}")).ok();
        }
        match job {
            Job::Import(source) => import(wallet.as_ref(), profile, &source, &answer),
            job => {
                let done = wallet.as_ref().ok_or_else(|| zbus::Error::Failure("there is no wallet".into())).and_then(|w| one(w, profile, job, &answer));
                if let Err(e) = done {
                    let _ = answer.send(Reply::Failed(trf("The wallet: {}", &[e.to_string()])));
                    // (it may have been started again: a new session next time)
                    wallet = None;
                }
            }
        }
        waker.wake();
    }
}

impl Web {
    /// passwords.js of page `tab` spoke.
    pub(crate) fn form_said(&mut self, tab: u32, what: &str) {
        let Ok(form) = serde_json::from_str::<Form>(what) else { return };
        // (what the page's frame says it is must be what the tab shows)
        let shown = self.tabs.get(tab).and_then(|t| crate::import::origin(&t.uri));
        let same = shown.as_deref() == Some(form.origin.to_ascii_lowercase().as_str());
        if !self.prefs.passwords {
            return;
        }
        match form.kind.as_str() {
            "form" if same => self.passwords.send(Job::Fill { tab, origin: form.origin, item: None }),
            "name" => drop(self.passwords.names.insert(tab, (form.origin, form.user))),
            // (signing in may have left the page already, so this one is not held to what the tab shows)
            "login" if !form.password.is_empty() => {
                let typed = self.passwords.names.get(&tab).filter(|n| n.0 == form.origin).map(|n| n.1.clone());
                let user = if form.user.is_empty() { typed.unwrap_or_default() } else { form.user };
                self.passwords.send(Job::Check { origin: form.origin, user, password: form.password });
            }
            _ => {}
        }
    }

    /// What came from the wallet; true when the window is to be drawn again.
    pub(crate) fn take_passwords(&mut self, host: &mut Host) -> bool {
        let Some((_, heard)) = &self.passwords.worker else { return false };
        let replies: Vec<Reply> = heard.try_iter().collect();
        let any = !replies.is_empty();
        for reply in replies {
            match reply {
                Reply::Index(all) => (self.passwords.index, self.passwords.listed) = (all, true),
                Reply::Fill { tab, origin, what } => {
                    // (only the engine's front page can be told)
                    if self.tabs.peek().is_some_and(|t| t.id == tab) {
                        let several = self.passwords.index.iter().filter(|l| l.origin == origin).count() > 1;
                        self.passwords.choose = several.then_some((tab, origin));
                        self.tell(format_args!("fill {what}"));
                    }
                }
                Reply::Offer(offer) => self.passwords.offer = Some(offer),
                Reply::Copy(password) => host.copy = Some(password),
                Reply::Imported { taken, saved } => self.take_import(*taken, saved),
                Reply::Failed(why) => {
                    self.passwords.importing = false;
                    self.passwords.status = why.clone();
                    self.notice = Some((why, std::time::Instant::now()));
                }
            }
        }
        any
    }

    fn take_import(&mut self, taken: Taken, passwords: usize) {
        let (bookmarks, history) = self.store.import(&taken.bookmarks, &taken.history);
        let mut cookies = 0;
        if self.engine.is_some() {
            for line in taken.cookies.iter().filter_map(|c| c.line()) {
                self.tell(format_args!("{line}"));
                cookies += 1;
            }
        }
        self.passwords.importing = false;
        let mut said = trf("Imported: {} bookmarks, {} pages of history, {} cookies, {} passwords.", &[bookmarks.to_string(), history.to_string(), cookies.to_string(), passwords.to_string()]);
        if taken.unreadable > 0 {
            said = format!("{said} {}", trf("{} could not be opened with the keys in the wallet.", &[taken.unreadable.to_string()]));
        }
        self.passwords.status = said.clone();
        self.notice = Some((said, std::time::Instant::now()));
    }

    /// The card at the upper right: a password to save, or the names to choose between.
    pub(crate) fn password_card(&mut self, ui: &mut Ui<'_>, width: f32, top: f32, host: &mut Host) {
        self.passwords.card = None;
        if self.page_full {
            return;
        }
        let ink = ui.ink;
        const W: f32 = 344.0;
        let x = (width - W - 12.0).max(8.0).round();
        if let Some(offer) = &self.passwords.offer {
            let r = [x, top + 8.0, W, 138.0];
            self.passwords.card = Some(r);
            ui.sheet(r, 14.0);
            let title = tr(if offer.update { "Update the password?" } else { "Save the password?" });
            ui.text_raw(r[0] + 18.0, r[1] + 30.0, &title, 15.0, true, ink, 0.95, Align::Left);
            let who = fit(ui, &format!("{}  ·  {}", site_name(&offer.origin), offer.user), 13.0, false, W - 36.0);
            ui.text_raw(r[0] + 18.0, r[1] + 55.0, &who, 13.0, false, ink, 0.7, Align::Left);
            ui.text_raw(r[0] + 18.0, r[1] + 77.0, &"•".repeat(offer.password.chars().count().min(24)), 13.0, false, ink, 0.55, Align::Left);
            let y = r[1] + r[3] - 44.0;
            let save = ui.button([r[0] + W - 102.0, y, 86.0, 30.0], if offer.update { "Update" } else { "Save" }, true);
            let later = ui.button([r[0] + W - 214.0, y, 104.0, 30.0], "Not now", false);
            let never = !offer.update && ui.button([r[0] + 16.0, y, 80.0, 30.0], "Never", false);
            if save || later || never {
                if let Some(o) = self.passwords.offer.take() {
                    if save {
                        self.passwords.send(Job::Save { origin: o.origin, user: o.user, password: o.password });
                    } else if never {
                        self.passwords.send(Job::Never(o.origin));
                    }
                }
                ui.click = false;
                host.redraw = true;
            }
            return;
        }
        let Some((tab, origin)) = self.passwords.choose.clone() else { return };
        if !self.tabs.peek().is_some_and(|t| t.id == tab && crate::import::origin(&t.uri).as_deref() == Some(origin.as_str())) {
            return;
        }
        let names: Vec<Login> = self.passwords.index.iter().filter(|l| l.origin == origin).take(5).cloned().collect();
        let r = [x, top + 8.0, W, 48.0 + names.len() as f32 * 36.0 + 8.0];
        self.passwords.card = Some(r);
        ui.sheet(r, 14.0);
        ui.text_raw(r[0] + 18.0, r[1] + 30.0, &tr("Sign in as"), 14.0, true, ink, 0.95, Align::Left);
        if chebrium::widgets::round_button(ui, r[0] + W - 24.0, r[1] + 24.0, "x", chebrium::widgets::Round::ink(26.0).glyph(13.0)) {
            self.passwords.choose = None;
            host.redraw = true;
        }
        for (i, login) in names.into_iter().enumerate() {
            let name = if login.user.is_empty() { tr("(no name)").into_owned() } else { login.user.clone() };
            let name = fit(ui, &name, 13.0, false, W - 60.0);
            if ui.button([r[0] + 12.0, r[1] + 46.0 + i as f32 * 36.0, W - 24.0, 30.0], &name, false) {
                self.passwords.send(Job::Fill { tab, origin: origin.clone(), item: Some(login.item) });
                self.passwords.choose = None;
                ui.click = false;
                host.redraw = true;
            }
        }
    }
}
