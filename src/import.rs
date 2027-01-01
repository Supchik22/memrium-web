//! Bringing a profile over from a Chromium browser (Brave, Chrome, Chromium): bookmarks, history, cookies (so that one
//! stays signed in) and saved passwords. The other browser's files are only read, from a private copy of them.

use crate::wallet::Wallet;
use aes::cipher::{block_padding::Pkcs7, BlockDecryptMut, KeyIvInit};
use memrium_web_core::{acceptable, clean_title, Visited, KEPT};
use rusqlite::Connection;
use sha2::{Digest, Sha256};
use std::os::unix::fs::DirBuilderExt;
use std::path::{Path, PathBuf};

/// The browsers looked for: the name, its folder under the config folder, and the name its key is kept by.
const BROWSERS: [(&str, &str, &str, &str); 3] = [("Brave", "BraveSoftware/Brave-Browser", "brave", "Brave"), ("Chrome", "google-chrome", "chrome", "Chrome"), ("Chromium", "chromium", "chromium", "Chromium")];

/// One profile of one browser.
#[derive(Clone, Debug)]
pub struct Source {
    pub label: String,
    browser: usize,
    dir: PathBuf,
}

#[derive(Debug, PartialEq)]
pub struct Cookie {
    pub domain: String,
    pub path: String,
    /// seconds since 1970; 0: until the browser is closed
    pub expires: i64,
    pub secure: bool,
    pub http_only: bool,
    /// 0 none, 1 lax, 2 strict
    pub same_site: u8,
    pub name: String,
    pub value: String,
}

impl Cookie {
    /// The line the engine is told (`None`: it cannot be told on one line).
    pub fn line(&self) -> Option<String> {
        let plain = |s: &str| !s.contains(['\t', '\r', '\n', '\0']);
        ([&self.domain, &self.path, &self.name, &self.value].into_iter().all(|s| plain(s)) && !self.domain.is_empty() && !self.name.is_empty())
            .then(|| format!("cookie\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}", self.domain, self.path, self.expires, u8::from(self.secure), u8::from(self.http_only), self.same_site, self.name, self.value))
    }
}

#[derive(Default)]
pub struct Taken {
    /// address and title, in the other browser's order
    pub bookmarks: Vec<(String, String)>,
    pub history: Vec<Visited>,
    pub cookies: Vec<Cookie>,
    /// origin, name, password
    pub logins: Vec<(String, String, String)>,
    /// cookies and passwords no key opened
    pub unreadable: usize,
}

fn config_home() -> PathBuf {
    std::env::var_os("XDG_CONFIG_HOME").map(PathBuf::from).filter(|p| p.is_absolute()).unwrap_or_else(|| PathBuf::from(std::env::var_os("HOME").unwrap_or_default()).join(".config"))
}

/// The profiles there are to bring over.
pub fn sources() -> Vec<Source> {
    sources_in(&config_home())
}

fn sources_in(config: &Path) -> Vec<Source> {
    let mut out = Vec::new();
    for (browser, (name, folder, _, _)) in BROWSERS.iter().enumerate() {
        let root = config.join(folder);
        let Ok(text) = std::fs::read(root.join("Local State")) else { continue };
        let Ok(state) = serde_json::from_slice::<serde_json::Value>(&text) else { continue };
        let Some(profiles) = state["profile"]["info_cache"].as_object() else { continue };
        for (folder, info) in profiles {
            let dir = root.join(folder);
            if dir.join("History").is_file() || dir.join("Bookmarks").is_file() {
                let called = info["name"].as_str().filter(|n| !n.is_empty()).unwrap_or(folder);
                out.push(Source { label: format!("{name}: {called}"), browser, dir });
            }
        }
    }
    out
}

/// Chromium counts microseconds since 1601; we count milliseconds since 1970.
fn milliseconds(chromium: i64) -> u64 {
    (chromium / 1000 - 11_644_473_600_000).max(0) as u64
}

fn bookmarks(text: &[u8]) -> Vec<(String, String)> {
    fn walk(node: &serde_json::Value, out: &mut Vec<(String, String)>) {
        if let Some(url) = node["url"].as_str().filter(|u| acceptable(u)) {
            out.push((url.to_string(), clean_title(node["name"].as_str().unwrap_or(""))));
        }
        for child in node["children"].as_array().into_iter().flatten() {
            walk(child, out);
        }
    }
    let mut out = Vec::new();
    let Ok(all) = serde_json::from_slice::<serde_json::Value>(text) else { return out };
    for root in ["bookmark_bar", "other", "synced"] {
        walk(&all["roots"][root], &mut out);
    }
    out
}

/// A copy of one of the profile's databases that is ours alone (the other browser keeps its own locked while it runs),
/// deleted when done with.
struct Copy {
    dir: PathBuf,
    db: Option<Connection>,
}

impl Copy {
    fn of(file: &Path) -> Option<Copy> {
        static COUNT: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
        if !file.is_file() {
            return None;
        }
        let base = std::env::var_os("XDG_RUNTIME_DIR").map(PathBuf::from).unwrap_or_else(std::env::temp_dir);
        let dir = base.join(format!("memrium-web-import-{}-{}", std::process::id(), COUNT.fetch_add(1, std::sync::atomic::Ordering::Relaxed)));
        std::fs::DirBuilder::new().mode(0o700).create(&dir).ok()?;
        let mut copy = Copy { dir, db: None };
        let at = copy.dir.join("db");
        std::fs::copy(file, &at).ok()?;
        for tail in ["-journal", "-wal"] {
            let mut extra = file.as_os_str().to_owned();
            extra.push(tail);
            let _ = std::fs::copy(extra, copy.dir.join(format!("db{tail}")));
        }
        copy.db = Connection::open(at).ok();
        copy.db.is_some().then_some(copy)
    }

    fn db(&self) -> &Connection {
        self.db.as_ref().expect("opened in `of`")
    }
}

impl Drop for Copy {
    fn drop(&mut self) {
        self.db = None;
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

fn history(db: &Connection) -> rusqlite::Result<Vec<Visited>> {
    let mut ask = db.prepare("select url, title, visit_count, last_visit_time from urls where hidden = 0 order by last_visit_time desc limit ?1")?;
    let rows = ask.query_map([KEPT as i64], |r| {
        Ok(Visited { url: r.get(0)?, title: clean_title(&r.get::<_, String>(1).unwrap_or_default()), visits: r.get::<_, i64>(2)?.clamp(1, u32::MAX as i64) as u32, last: milliseconds(r.get(3)?) })
    })?;
    Ok(rows.flatten().filter(|v| acceptable(&v.url)).collect())
}

type Key = [u8; 16];

fn key_of(password: &[u8]) -> Key {
    let mut key = [0; 16];
    pbkdf2::pbkdf2_hmac::<sha1::Sha1>(password, b"saltysalt", 1, &mut key);
    key
}

/// The keys the browser's secrets may be sealed with: what the wallet holds for it, and the two it uses without one.
fn keys(browser: usize, wallet: Option<&Wallet>) -> Vec<Key> {
    let (_, _, app, title) = BROWSERS[browser];
    let mut out = Vec::new();
    if let Some(wallet) = wallet {
        for item in wallet.search(&[("application", app)]).unwrap_or_default() {
            if let Ok(secret) = wallet.secret(&item.path) {
                out.push(key_of(&secret));
            }
        }
    }
    if let Some(password) = Wallet::kwallet(&format!("{title} Keys"), &format!("{title} Safe Storage")) {
        out.push(key_of(password.as_bytes()));
    }
    out.push(key_of(b"peanuts"));
    out.push(key_of(b""));
    out
}

/// `v10`/`v11` and AES-128-CBC. `host`: newer cookies begin with its hash, which also tells the right key from a wrong one.
fn open_value(sealed: &[u8], host: Option<&str>, keys: &[Key]) -> Option<String> {
    let body = sealed.strip_prefix(b"v10").or_else(|| sealed.strip_prefix(b"v11"))?;
    keys.iter().find_map(|key| {
        let mut buf = body.to_vec();
        let plain = cbc::Decryptor::<aes::Aes128>::new(key.into(), &[b' '; 16].into()).decrypt_padded_mut::<Pkcs7>(&mut buf).ok()?;
        let plain = match host {
            Some(host) => plain.strip_prefix(Sha256::digest(host).as_slice())?,
            None => plain,
        };
        String::from_utf8(plain.to_vec()).ok()
    })
}

fn cookies(db: &Connection, keys: &[Key], now: u64, out: &mut Taken) -> rusqlite::Result<()> {
    let version: i64 = db.query_row("select value from meta where key = 'version'", [], |r| r.get::<_, String>(0)).ok().and_then(|v| v.parse().ok()).unwrap_or(0);
    // (a partitioned cookie belongs to one site's frame of another; there is nowhere to put that)
    let mut ask = db.prepare("select host_key, name, value, encrypted_value, path, expires_utc, is_secure, is_httponly, has_expires, samesite, top_frame_site_key from cookies")?;
    let mut rows = ask.query([])?;
    while let Some(r) = rows.next()? {
        if !r.get::<_, String>(10).unwrap_or_default().is_empty() {
            continue;
        }
        let domain: String = r.get(0)?;
        let (plain, sealed): (String, Vec<u8>) = (r.get(2)?, r.get(3)?);
        let expires = if r.get::<_, bool>(8)? { (milliseconds(r.get(5)?) / 1000) as i64 } else { 0 };
        if expires != 0 && (expires as u64) < now / 1000 {
            continue;
        }
        let value = if sealed.is_empty() { Some(plain) } else { open_value(&sealed, (version >= 24).then_some(domain.as_str()), keys) };
        let Some(value) = value else {
            out.unreadable += 1;
            continue;
        };
        out.cookies.push(Cookie { domain, name: r.get(1)?, value, path: r.get(4)?, expires, secure: r.get(6)?, http_only: r.get(7)?, same_site: r.get::<_, i64>(9)?.clamp(0, 2) as u8 });
    }
    Ok(())
}

/// The part of an address a password belongs to: `https://host[:port]`.
pub fn origin(url: &str) -> Option<String> {
    let (scheme, rest) = url.split_once("://")?;
    let host = rest.split(['/', '?', '#']).next()?.rsplit('@').next()?;
    (matches!(scheme, "http" | "https") && !host.is_empty()).then(|| format!("{scheme}://{}", host.to_ascii_lowercase()))
}

fn logins(db: &Connection, keys: &[Key], out: &mut Taken) -> rusqlite::Result<()> {
    let mut ask = db.prepare("select origin_url, username_value, password_value from logins where blacklisted_by_user = 0 order by date_last_used desc")?;
    let mut rows = ask.query([])?;
    while let Some(r) = rows.next()? {
        let Some(origin) = origin(&r.get::<_, String>(0)?) else { continue };
        let (user, sealed): (String, Vec<u8>) = (r.get(1)?, r.get(2)?);
        if sealed.is_empty() {
            continue;
        }
        let Some(password) = open_value(&sealed, None, keys) else {
            out.unreadable += 1;
            continue;
        };
        // (the one used last, where there are two for one name)
        if !out.logins.iter().any(|l| l.0 == origin && l.1 == user) {
            out.logins.push((origin, user, password));
        }
    }
    Ok(())
}

/// Everything of `source`; what cannot be read is left out, and said only if nothing at all could be.
pub fn read(source: &Source, wallet: Option<&Wallet>, now: u64) -> Result<Taken, String> {
    let mut out = Taken::default();
    let mut any = false;
    if let Ok(text) = std::fs::read(source.dir.join("Bookmarks")) {
        out.bookmarks = bookmarks(&text);
        any = true;
    }
    if let Some(copy) = Copy::of(&source.dir.join("History")) {
        match history(copy.db()) {
            Ok(h) => (out.history, any) = (h, true),
            Err(e) => eprintln!("memrium_web: import: history: {e}"),
        }
    }
    let keys = keys(source.browser, wallet);
    let jar = ["Cookies", "Network/Cookies"].iter().map(|n| source.dir.join(n)).find(|p| p.is_file());
    if let Some(copy) = jar.and_then(|p| Copy::of(&p)) {
        match cookies(copy.db(), &keys, now, &mut out) {
            Ok(()) => any = true,
            Err(e) => eprintln!("memrium_web: import: cookies: {e}"),
        }
    }
    if let Some(copy) = Copy::of(&source.dir.join("Login Data")) {
        match logins(copy.db(), &keys, &mut out) {
            Ok(()) => any = true,
            Err(e) => eprintln!("memrium_web: import: passwords: {e}"),
        }
    }
    if any {
        Ok(out)
    } else {
        Err(chebrium::i18n::tr("Nothing could be read from that profile.").into_owned())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use aes::cipher::BlockEncryptMut;

    fn seal(plain: &[u8], key: &Key) -> Vec<u8> {
        let mut out = b"v11".to_vec();
        out.extend(cbc::Encryptor::<aes::Aes128>::new(key.into(), &[b' '; 16].into()).encrypt_padded_vec_mut::<Pkcs7>(plain));
        out
    }

    #[test]
    fn a_profile_is_read_with_the_right_key() {
        let root = std::env::temp_dir().join(format!("memrium-web-import-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let dir = root.join("BraveSoftware/Brave-Browser/Default");
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(root.join("BraveSoftware/Brave-Browser/Local State"), r#"{"profile":{"info_cache":{"Default":{"name":"Home"}}}}"#).unwrap();
        std::fs::write(dir.join("Bookmarks"), r#"{"roots":{"bookmark_bar":{"children":[{"type":"folder","children":[{"url":"https://a.org/","name":"A"},{"url":"chrome://settings","name":"no"}]}]}}}"#).unwrap();
        let key = key_of(b"peanuts");
        let db = Connection::open(dir.join("Cookies")).unwrap();
        db.execute_batch("create table meta(key text, value text); insert into meta values('version','24');
            create table cookies(host_key text, name text, value text, encrypted_value blob, path text, expires_utc int, is_secure int, is_httponly int, has_expires int, samesite int, top_frame_site_key text);").unwrap();
        let mut plain = Sha256::digest(".a.org").to_vec();
        plain.extend(b"secret");
        for (name, sealed) in [("in", seal(&plain, &key)), ("shut", seal(&plain, &key_of(b"another")))] {
            db.execute("insert into cookies values('.a.org', ?1, '', ?2, '/', 0, 1, 1, 0, -1, '')", rusqlite::params![name, sealed]).unwrap();
        }
        let db = Connection::open(dir.join("Login Data")).unwrap();
        db.execute_batch("create table logins(origin_url text, username_value text, password_value blob, blacklisted_by_user int, date_last_used int);").unwrap();
        db.execute("insert into logins values('https://A.org/login?x', 'me', ?1, 0, 1)", [seal(b"pass", &key)]).unwrap();

        let found = sources_in(&root);
        assert_eq!(found[0].label, "Brave: Home");
        let out = read(&found[0], None, 1_000_000).unwrap();
        assert_eq!(out.bookmarks, [("https://a.org/".to_string(), "A".to_string())]);
        assert_eq!(out.cookies.len(), 1);
        assert_eq!(out.cookies[0].line().unwrap(), "cookie\t.a.org\t/\t0\t1\t1\t0\tin\tsecret");
        assert_eq!(out.logins, [("https://a.org".to_string(), "me".to_string(), "pass".to_string())]);
        assert_eq!(out.unreadable, 1);
        let _ = std::fs::remove_dir_all(&root);
    }
}
