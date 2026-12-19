#pragma once
#include "pw_core.h"
#include "sync_backend.h"
#include "sync_keys.h"
#include <string>
#include <vector>

// Passwords: logins (user name, password, websites, notes, a one-time code) and passkeys,
// kept in a folder of their own, normally inside a sync folder: the sync takes them to the
// user's other PCs like any file. Every entry is a file of its own, so two PCs changing
// different entries never conflict (docs/passwords.md has the formats).
//
//   keys.epk        the vault's keys (random), sealed under the sync ring's current user
//                   master key: every PC that has the user's sync keys opens it, nothing else
//   <id>.epw        one entry, sealed under one of those keys
//
// The ring moves on (a device removed, a new sync password): the next PC that opens the
// vault with the new ring makes a new key, seals the keys under the new ring only and seals
// every entry again under the new key, so the removed device can't read what is written
// after. Two PCs that change one entry at once: the sync keeps both files ("conflicted copy"),
// and the vault takes the newer, keeping the other's password in the entry's history.
namespace pw {

struct Entry {
    std::string id;                         // 32 hex
    std::wstring title, username, password, urls, notes, totp;   // urls: one per line
    std::wstring history;                   // earlier passwords: "<date>\t<password>" lines, newest first
    uint64_t created = 0, modified = 0;     // FILETIME (UTC)
    // a passkey (rpId set): made through Windows' passkey dialog (pw_passkey.h)
    std::wstring rpId, rpName, userName, userDisplayName;
    Bytes credId, userHandle, key;          // key: P256::priv
    std::vector<std::pair<uint16_t, Bytes>> unknown;   // fields of a newer version: kept as they are

    bool is_passkey() const { return !rpId.empty(); }
    Bytes serialize() const;
    bool parse(const Bytes& b);
    void wipe();
};

std::string new_entry_id();
uint64_t now_filetime();

class Vault {
public:
    ~Vault();
    // Opens the vault in `folder` with this PC's sync keys. No vault there yet: a new one when
    // `create` (else NotFound). Locked: the keys it was sealed with aren't this PC's (yet).
    sync::Result open(const std::wstring& folder, synckeys::KeyStore& ks, bool create);
    bool is_open() const { return !m_keys.empty(); }
    sync::Result reload();                  // the entries again (another PC's changes came in)
    const std::vector<Entry>& entries() const { return m_entries; }
    const Entry* find(const std::string& id) const;
    // a new entry (empty id: one is given) or a changed one: modified set, a changed password
    // goes into the history
    sync::Result save(Entry& e);
    sync::Result remove(const std::string& id);
    const std::wstring& folder() const { return m_folder; }
    // files that couldn't be read (damaged, or sealed under keys this PC doesn't have)
    const std::vector<std::wstring>& unreadable() const { return m_unreadable; }
    void close();

    static constexpr wchar_t kKeyFile[] = L"keys.epk";

private:
    struct VKey { uint8_t id[8]; crypto::Key key; };
    std::wstring m_folder;
    std::string m_vaultId;                  // 32 hex
    std::vector<VKey> m_keys;               // m_current is the one new entries use
    size_t m_current = 0;
    std::vector<Entry> m_entries;
    std::vector<std::wstring> m_unreadable;
    synckeys::KeyStore* m_ks = nullptr;

    sync::Result write_keys(const synckeys::Ring& ring);
    sync::Result write_entry(const Entry& e);
    bool read_entry(const std::wstring& file, Entry& e) const;
    const VKey* key_by_id(const uint8_t id[8]) const;
};

std::wstring entry_file_name(const std::string& id);     // "<id>.epw"

// Where the passwords are kept: Passwords.ini beside settings.ini ("folder=" line). "" when
// not chosen yet.
std::wstring vault_folder_setting();
bool set_vault_folder_setting(const std::wstring& folder);

} // namespace pw
