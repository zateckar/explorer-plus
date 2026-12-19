#pragma once
#include "pw_core.h"
#include "pw_kdbx.h"
#include "sync_backend.h"
#include "sync_keys.h"
#include <map>
#include <string>
#include <vector>

// Passwords: a KeePass database (KDBX 4, pw_kdbx.h), normally in a sync folder, so KeePass
// apps open it too (with its master password) and the sync takes it to the user's other PCs.
//
//   Passwords.kdbx      the database
//   Passwords.kdbx.epk  its key, sealed under the sync ring's current user master key: every
//                       PC with the user's sync keys opens the database without asking
//
// This PC also remembers the key (Credential Manager), so a PC without sync keys asks once.
// Entries are KeePass entries (UUID, Title, UserName, Password, URL, Notes); more websites in
// KP2A_URL fields; the one-time code in "otp" (KeePassXC's otpauth:// link; KeePass' own
// TimeOtp-* fields are read too); passkeys in KeePassXC's KPEX_PASSKEY_* fields, so passkeys
// made here work in KeePassXC and the other way round. A changed entry keeps its earlier
// version in its history, as KeePass does; a deleted one goes to the Recycle Bin group.
//
// Two PCs (or a PC and a phone) changing the database at once: the sync keeps both files
// ("Passwords (conflicted copy, PC, date).kdbx"), and the next PC that opens it merges them
// entry by entry, as KeePassXC does: the newer version of each entry wins, the other goes into
// its history; deletions and moves between groups count by their time.
namespace pw {

struct Entry {
    std::string id;                         // the KeePass UUID, 32 hex
    std::wstring title, username, password, notes, totp;
    std::wstring urls;                      // one per line: URL, then the KP2A_URL fields
    std::wstring group;                     // its group's path below the top ("" in the top group)
    std::wstring history;                   // earlier passwords: "<date>\t<password>" lines, newest first
    uint64_t created = 0, modified = 0;     // FILETIME (UTC)
    // a passkey (rpId set)
    std::wstring rpId, rpName, userName, userDisplayName;
    Bytes credId, userHandle;
    Bytes key;                              // P256::priv; empty when it isn't a P-256 key (made by another app)

    bool is_passkey() const { return !rpId.empty(); }
    void wipe();
};

uint64_t now_filetime();

class Vault {
public:
    ~Vault();
    // With the key this PC remembers, or the one sealed with the sync keys beside the file.
    // NotFound: no such file. Locked: no remembered key, or it isn't right any more (the
    // master password was changed elsewhere): ask the master password (open_with).
    // Rejected: not a database this can open (KDBX 3, another cipher); Fatal: damaged.
    sync::Result open(const std::wstring& path, synckeys::KeyStore& ks);
    // with the key from what the user typed; remembered when it's right
    sync::Result open_with(const std::wstring& path, synckeys::KeyStore& ks, const crypto::Key& composite);
    // a new database at `path` (none there yet), opened
    sync::Result create(const std::wstring& path, synckeys::KeyStore& ks, const crypto::Key& composite);
    sync::Result change_key(const crypto::Key& composite);
    // the file again when it changed (the sync brought another PC's version, or a conflicted copy to merge)
    sync::Result reload();
    // reload() has something to read (cheap: the file's size and time, the conflicted copies)
    bool stale() const;
    // the database (and its sealed key) to a new file there's nothing at yet
    sync::Result move_to(const std::wstring& path);
    // conflicted copies that don't open with this database's key (saved before or after its
    // master password changed): left beside it, not merged
    std::vector<std::wstring> unmerged() const;
    // one of those, opened with its own master password, merged in, then deleted
    sync::Result merge_copy(const std::wstring& copyPath, const crypto::Key& composite);

    bool is_open() const { return m_open; }
    const std::vector<Entry>& entries() const { return m_entries; }
    const Entry* find(const std::string& id) const;
    // a new entry (empty id: one is given) or a changed one; the earlier version goes into its history
    sync::Result save(Entry& e);
    // into the Recycle Bin group (or for good, when the database has none)
    sync::Result remove(const std::string& id);
    const std::wstring& path() const { return m_path; }
    // the master key was set before the sync keys last changed (a device was removed?): that
    // device could still open the database; the user should change the master password
    bool key_predates_sync_keys() const;
    bool has_sync_keys() const;
    void close();

private:
    std::wstring m_path;
    synckeys::KeyStore* m_ks = nullptr;
    crypto::Key m_composite;
    kdbx::Database m_db;
    kdbx::KeyCache m_cache;
    bool m_open = false;
    uint64_t m_stampSize = 0, m_stampTime = 0;
    std::string m_since;                    // umk_id of the ring generation when the key was set
    std::vector<Entry> m_entries;
    std::map<std::wstring, std::pair<uint64_t, uint64_t>> m_unmerged;  // copy -> its size and time when it didn't open

    std::vector<std::wstring> pending_copies() const;
    sync::Result load(const crypto::Key& composite);
    sync::Result write();
    sync::Result refresh();
    void remember(bool newKey);
    void rebuild();
    bool changed_on_disk() const;
};

// the sealed key beside the database
std::wstring sealed_key_path(const std::wstring& dbPath);
// this PC has a key for the database (remembered, or sealed with its sync keys); quick: it
// doesn't open the database, so the key may still turn out wrong
bool has_key_for(const std::wstring& dbPath, synckeys::KeyStore& ks);
// one database into another: every entry, group and deletion of `from` (KeePassXC's merge)
void merge(kdbx::Database& into, const kdbx::Database& from);

// passkeys as KeePassXC keeps them
std::string base64url(const Bytes& b);
bool unbase64url(std::string_view s, Bytes& out);
std::string pem_from_p256(const Bytes& priv);           // PKCS#8, "-----BEGIN PRIVATE KEY-----"
bool p256_from_pem(std::string_view pem, Bytes& priv);  // false: not a P-256 key

// Where the passwords are kept: Passwords.ini beside settings.ini ("file=" line); "" when not chosen yet.
std::wstring vault_file_setting();
bool set_vault_file_setting(const std::wstring& path);

} // namespace pw
