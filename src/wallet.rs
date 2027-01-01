//! The desktop's wallet, over the Secret Service (`org.freedesktop.secrets`: `memrium_secrets`, KWallet, GNOME
//! Keyring). The calls block, and unlocking may wait for the person: they are made from a thread of their own.

use std::collections::HashMap;
use zbus::blocking::{Connection, Proxy};
use zbus::zvariant::{ObjectPath, OwnedObjectPath, OwnedValue, Value};

const BUS: &str = "org.freedesktop.secrets";
const ROOT: &str = "/org/freedesktop/secrets";
const SERVICE: &str = "org.freedesktop.Secret.Service";

pub struct Wallet {
    bus: Connection,
    session: OwnedObjectPath,
}

pub struct Item {
    pub path: OwnedObjectPath,
    pub attributes: HashMap<String, String>,
}

type Secret = (OwnedObjectPath, Vec<u8>, Vec<u8>, String);

fn path(p: &str) -> zbus::Result<OwnedObjectPath> {
    Ok(ObjectPath::try_from(p)?.into())
}

impl Wallet {
    pub fn open() -> zbus::Result<Wallet> {
        let bus = Connection::session()?;
        let service = Proxy::new(&bus, BUS, ROOT, SERVICE)?;
        let (_, session): (OwnedValue, OwnedObjectPath) = service.call("OpenSession", &("plain", Value::from("")))?;
        drop(service);
        Ok(Wallet { bus, session })
    }

    fn service(&self) -> zbus::Result<Proxy<'_>> {
        Proxy::new(&self.bus, BUS, ROOT, SERVICE)
    }

    /// Asks for what is locked to be opened; the wallet shows its own question.
    fn unlock(&self, objects: &[OwnedObjectPath]) -> zbus::Result<()> {
        let (_, prompt): (Vec<OwnedObjectPath>, OwnedObjectPath) = self.service()?.call("Unlock", &(objects,))?;
        if prompt.as_str() == "/" {
            return Ok(());
        }
        let prompt = Proxy::new(&self.bus, BUS, prompt, "org.freedesktop.Secret.Prompt")?;
        let mut done = prompt.receive_signal("Completed")?;
        prompt.call::<_, _, ()>("Prompt", &("",))?;
        let dismissed = done.next().and_then(|m| m.body().deserialize::<(bool, OwnedValue)>().ok()).is_none_or(|b| b.0);
        if dismissed {
            return Err(zbus::Error::Failure("the wallet stayed locked".into()));
        }
        Ok(())
    }

    /// The items that carry all of `want`.
    pub fn search(&self, want: &[(&str, &str)]) -> zbus::Result<Vec<Item>> {
        let want: HashMap<&str, &str> = want.iter().copied().collect();
        let (mut found, locked): (Vec<OwnedObjectPath>, Vec<OwnedObjectPath>) = self.service()?.call("SearchItems", &(want,))?;
        if !locked.is_empty() {
            self.unlock(&locked)?;
            found.extend(locked);
        }
        found
            .into_iter()
            .map(|p| {
                let item = Proxy::new(&self.bus, BUS, p.clone(), "org.freedesktop.Secret.Item")?;
                let attributes: HashMap<String, String> = item.get_property("Attributes")?;
                Ok(Item { path: p, attributes })
            })
            .collect()
    }

    pub fn secret(&self, item: &OwnedObjectPath) -> zbus::Result<Vec<u8>> {
        let one = Proxy::new(&self.bus, BUS, item.clone(), "org.freedesktop.Secret.Item")?;
        let (secret,): (Secret,) = one.call("GetSecret", &(&self.session,))?;
        Ok(secret.2)
    }

    /// Keeps a secret in the default collection; one with exactly these attributes is replaced.
    pub fn keep(&self, label: &str, attributes: &[(&str, &str)], secret: &[u8]) -> zbus::Result<()> {
        let mut collection: OwnedObjectPath = self.service()?.call("ReadAlias", &("default",))?;
        if collection.as_str() == "/" {
            collection = path(&format!("{ROOT}/aliases/default"))?;
        }
        self.unlock(std::slice::from_ref(&collection))?;
        let attributes: HashMap<&str, &str> = attributes.iter().copied().collect();
        let mut properties: HashMap<&str, Value> = HashMap::new();
        properties.insert("org.freedesktop.Secret.Item.Label", Value::from(label));
        properties.insert("org.freedesktop.Secret.Item.Attributes", Value::from(attributes));
        let secret: Secret = (self.session.clone(), Vec::new(), secret.to_vec(), "text/plain".into());
        let collection = Proxy::new(&self.bus, BUS, collection, "org.freedesktop.Secret.Collection")?;
        collection.call::<_, _, (OwnedObjectPath, OwnedObjectPath)>("CreateItem", &(properties, secret, true))?;
        Ok(())
    }

    pub fn delete(&self, item: &OwnedObjectPath) -> zbus::Result<()> {
        let one = Proxy::new(&self.bus, BUS, item.clone(), "org.freedesktop.Secret.Item")?;
        one.call::<_, _, OwnedObjectPath>("Delete", &())?;
        Ok(())
    }

    /// A password KWallet's own interface holds (Chromium in a KDE session keeps its key there, not as an item).
    pub fn kwallet(folder: &str, key: &str) -> Option<String> {
        const APP: &str = "Memrium Web";
        let bus = Connection::session().ok()?;
        for (name, object) in [("org.kde.kwalletd6", "/modules/kwalletd6"), ("org.kde.kwalletd5", "/modules/kwalletd5")] {
            let daemon = zbus::blocking::fdo::DBusProxy::new(&bus).ok()?;
            if !daemon.name_has_owner(name.try_into().ok()?).unwrap_or(false) {
                continue;
            }
            let wallet = Proxy::new(&bus, name, object, "org.kde.KWallet").ok()?;
            let network: String = wallet.call("networkWallet", &()).ok()?;
            let handle: i32 = wallet.call("open", &(network.as_str(), 0i64, APP)).ok()?;
            if handle < 0 {
                continue;
            }
            let found: Option<String> = wallet.call("readPassword", &(handle, folder, key, APP)).ok();
            let _: Result<i32, _> = wallet.call("close", &(handle, false, APP));
            if let Some(found) = found.filter(|p| !p.is_empty()) {
                return Some(found);
            }
        }
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Against a real service: run on a private bus (`dbus-run-session`, with `memrium_secrets` started on it and a
    /// data folder of its own), never on the person's.
    #[test]
    #[ignore = "needs a secret service on a private bus"]
    fn a_secret_is_kept_found_replaced_and_removed() {
        let wallet = Wallet::open().unwrap();
        let attributes = [("xdg:schema", "ua.memrium.web.Test"), ("origin", "https://a.org"), ("username", "me")];
        wallet.keep("test", &attributes, b"one").unwrap();
        wallet.keep("test", &attributes, b"two").unwrap();
        let found = wallet.search(&[("xdg:schema", "ua.memrium.web.Test")]).unwrap();
        assert_eq!(found.len(), 1);
        assert_eq!(found[0].attributes["username"], "me");
        assert_eq!(wallet.secret(&found[0].path).unwrap(), b"two");
        wallet.delete(&found[0].path).unwrap();
        assert!(wallet.search(&[("xdg:schema", "ua.memrium.web.Test")]).unwrap().is_empty());
    }
}
