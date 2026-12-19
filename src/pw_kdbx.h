#pragma once
#include "crypto.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// KeePass databases (KDBX 4.0 and 4.1), what Passwords keeps its entries in (pw_vault.h), so
// KeePass, KeePassXC, KeePassDX, Strongbox and the rest open the same file.
//
// Read: AES-256-CBC or ChaCha20, Argon2d / Argon2id or AES-KDF, gzip or none. Written back
// with the database's own settings (a new master seed, IV and inner stream key each time).
// The XML is kept as a tree, every element and attribute as read, so whatever this code
// doesn't know (groups, attachments, icons, other apps' fields and settings) survives a save.
// KDBX 3.1 and Twofish aren't read: the caller says to save the file as KDBX 4 in KeePass.
namespace kdbx {

using crypto::Bytes;

// ------------------------------------------------------------------ gzip
uint32_t crc32(const void* data, size_t n, uint32_t crc = 0);
// raw deflate (RFC 1951); false when damaged or over `limit` bytes out
bool inflate(const uint8_t* data, size_t n, Bytes& out, size_t limit);
bool gunzip(const Bytes& in, Bytes& out, size_t limit = 512u << 20);
Bytes gzip(const Bytes& in);                    // stored blocks: valid gzip, not smaller

// ------------------------------------------------------------------ XML
struct Node {
    std::string name;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::string text;                           // an element without children: its text, as is
    std::vector<Node> children;

    Node* child(std::string_view n);
    const Node* child(std::string_view n) const;
    Node& need(std::string_view n);             // the child, added when missing
    Node& add(std::string n, std::string t = {});
    const std::string* attr(std::string_view n) const;
    void set_attr(std::string_view n, std::string v);
    void remove_attr(std::string_view n);
    std::string child_text(std::string_view n) const;   // "" when missing
};
// the document element of `s`; false (and `error`) when it isn't well-formed
bool xml_parse(std::string_view s, Node& root, std::string* error = nullptr);
std::string xml_write(const Node& root);

// ------------------------------------------------------------------ variant dictionary
struct VarDict {
    enum : uint8_t { UInt32 = 0x04, UInt64 = 0x05, Bool = 0x08, Int32 = 0x0C, Int64 = 0x0D, String = 0x18, ByteArray = 0x42 };
    struct Item { uint8_t type; std::string name; Bytes value; };
    std::vector<Item> items;
    bool parse(const uint8_t* p, size_t n);
    Bytes serialize() const;
    const Item* find(std::string_view name) const;
    uint64_t number(std::string_view name, uint64_t def) const;     // UInt32 / UInt64
    Bytes bytes(std::string_view name) const;
    void set(uint8_t type, std::string name, Bytes value);
    void set_u32(std::string name, uint32_t v);
    void set_u64(std::string name, uint64_t v);
};

// ------------------------------------------------------------------ keys
// SHA-256 of the components' hashes: the master password's (left out when empty, as KeePassXC
// does) and a key file's (key_file_hash)
crypto::Key composite_key(std::string_view passwordUtf8, const crypto::Key* keyFileHash = nullptr);
// a key file's 32 bytes: KeePass' XML key files (1.0 and 2.0), 32 raw bytes, 64 hex digits,
// or else the SHA-256 of the whole file
bool key_file_hash(const Bytes& file, crypto::Key& out);

// ------------------------------------------------------------------ the database
extern const uint8_t kCipherAes256[16], kCipherChaCha20[16];
extern const uint8_t kKdfAes[16], kKdfArgon2d[16], kKdfArgon2id[16];

struct Database {
    uint32_t version = 0x00040000;              // 4.0 (4.1: 0x00040001)
    Bytes cipher;                               // 16-byte cipher UUID
    uint32_t compression = 1;                   // 0 none, 1 gzip
    VarDict kdf;
    Bytes publicCustomData;                     // as read (a variant dictionary)
    std::vector<std::pair<uint8_t, Bytes>> otherHeader;     // fields of newer versions, kept
    std::vector<Bytes> binaries;                // attachments: flags byte | data (referenced by index)
    Node xml;                                   // <KeePassFile>

    Node& meta() { return xml.need("Meta"); }
    Node& root_group() { return xml.need("Root").need("Group"); }
};

// A new database: AES-256, gzip, Argon2id (64 MiB, 2 lanes), one root group named `name`.
Database create(const std::string& name);

// Unsupported: a cipher or key derivation this doesn't know; KeyDerivation: the key derivation's
// settings are out of range (Argon2 over 2 GiB or 64 lanes, AES-KDF over 10^9 rounds) or its
// memory couldn't be had
enum class Error { None, NotKdbx, OldVersion, Unsupported, WrongKey, Damaged, KeyDerivation };
// The derived key is slow on purpose (Argon2): kept for the next read or write with the same
// composite key and KDF parameters.
struct KeyCache {
    Bytes kdfParams;
    crypto::Key composite{}, transformed{};
    bool valid = false;
};
Error read(const Bytes& file, const crypto::Key& composite, Database& db, KeyCache* cache = nullptr);
bool write(const Database& db, const crypto::Key& composite, Bytes& out, KeyCache* cache = nullptr);
// cheap: is this a KDBX file, and which version (0 when not one)
uint32_t file_version(const Bytes& file);

// ------------------------------------------------------------------ values in the XML
// times: KDBX 4 writes base64 of the seconds since 0001-01-01 (UTC); older ISO 8601 text is read
uint64_t time_to_filetime(const std::string& text);         // 0 when unreadable
std::string filetime_to_time(uint64_t ft);
std::string now_time();
std::string uuid_text(const uint8_t u[16]);                 // base64
std::string new_uuid();
bool uuid_bytes(const std::string& text, uint8_t u[16]);
inline bool is_true(const std::string& s) { return s == "True" || s == "true" || s == "1"; }

} // namespace kdbx
