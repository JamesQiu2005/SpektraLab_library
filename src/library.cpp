#include "library.hpp"

#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <uuid/uuid.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <unordered_map>
#include <variant>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

#include "capture_one.hpp"

namespace fs = std::filesystem;

namespace spklib {

// --- small things ------------------------------------------------------------------------

std::string new_uuid() {
    static thread_local std::mt19937_64 rng{std::random_device{}() ^
                                            static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())};
    uint64_t a = rng(), b = rng();
    a = (a & 0xFFFFFFFFFFFF0FFFull) | 0x0000000000004000ull;  // version 4
    b = (b & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;  // RFC 4122 variant
    char buf[37];
    std::snprintf(buf, sizeof buf, "%08X-%04X-%04X-%04X-%012llX", unsigned(a >> 32), unsigned((a >> 16) & 0xFFFF),
                  unsigned(a & 0xFFFF), unsigned(b >> 48), static_cast<unsigned long long>(b & 0xFFFFFFFFFFFFull));
    return buf;
}

double now_unix() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(system_clock::now().time_since_epoch()).count();
}

namespace {

constexpr const char* kOriginC1 = "capture_one";
constexpr const char* kCatalogDb = "Library.spkdb";

/// Unicode NFC, so a path typed by the app and a path stored by Capture One
/// compare equal however each spelled "未命名文件夹" or "é". Identity off
/// Apple platforms for now (docs/DESIGN.md, open items).
std::string nfc(const std::string& s) {
#ifdef __APPLE__
    bool ascii = std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
    if (ascii) return s;
    CFStringRef in = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(s.data()), CFIndex(s.size()),
                                             kCFStringEncodingUTF8, false);
    if (!in) return s;
    CFMutableStringRef m = CFStringCreateMutableCopy(nullptr, 0, in);
    CFStringNormalize(m, kCFStringNormalizationFormC);
    CFIndex len = CFStringGetLength(m), used = 0;
    CFStringGetBytes(m, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, nullptr, 0, &used);
    std::string out(size_t(used), '\0');
    CFStringGetBytes(m, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false,
                     reinterpret_cast<UInt8*>(out.data()), used, &used);
    CFRelease(m);
    CFRelease(in);
    return out;
#else
    return s;
#endif
}

std::string iso(double t, bool utc) {
    time_t secs = static_cast<time_t>(std::floor(t));
    std::tm tm{};
    gmtime_r(&secs, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, utc ? "%Y-%m-%dT%H:%M:%SZ" : "%Y-%m-%dT%H:%M:%S", &tm);
    return buf;
}

/// "2024-01-08T23:39:04" (no zone) -> the floating value Capture One stores.
std::optional<double> parse_local(const std::string& s) {
    std::tm tm{};
    int y, mo, d, h = 0, mi = 0;
    double sec = 0;
    if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%lf", &y, &mo, &d, &h, &mi, &sec) < 3) return std::nullopt;
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = 0;
    return double(timegm(&tm)) + sec;
}

std::string lower_ext(const std::string& name) {
    auto dot = name.rfind('.');
    std::string e = dot == std::string::npos ? "" : name.substr(dot + 1);
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

std::string kind_for_extension(const std::string& name) {
    static const std::set<std::string> raw = {"nef", "arw", "cr2", "cr3", "raf", "dng", "orf", "rw2", "pef", "srw", "iiq", "3fr", "fff", "nrw", "rwl", "x3f", "erf", "mos", "dcr", "kdc", "mrw"};
    static const std::set<std::string> raster = {"jpg", "jpeg", "tif", "tiff", "png", "heic", "heif", "psd", "psb", "webp", "avif", "jxl"};
    static const std::set<std::string> movie = {"mov", "mp4", "m4v", "avi", "mts", "mxf"};
    std::string e = lower_ext(name);
    if (raw.count(e)) return "raw";
    if (raster.count(e)) return "raster";
    if (movie.count(e)) return "movie";
    // A half-frame pair's description file (0.3.1). No picture of its own to decode.
    if (e == "spektrapair") return "pair";
    return "other";
}

std::string join_path(const std::string& base, const std::string& rel_in) {
    std::string rel = rel_in;
    while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
    std::string b = base;
    while (b.size() > 1 && b.back() == '/') b.pop_back();
    if (rel.empty()) return b;
    return b == "/" ? "/" + rel : b + "/" + rel;
}

bool is_prefix_dir(const std::string& ancestor, const std::string& child) {
    if (ancestor == child) return false;
    if (ancestor == "/") return child.size() > 1 && child[0] == '/';
    return child.size() > ancestor.size() && child.compare(0, ancestor.size(), ancestor) == 0 &&
           child[ancestor.size()] == '/';
}

/// Strings that name things in params. Throws invalid_params with the key.
std::string need_string(const Json& p, const char* key) {
    if (!p.is_object() || !p.contains(key) || !p[key].is_string() || p[key].get<std::string>().empty())
        throw ApiError("invalid_params", std::string("'") + key + "' must be a non-empty string");
    return p[key].get<std::string>();
}

std::vector<std::string> string_list(const Json& p, const char* key) {
    std::vector<std::string> out;
    if (!p.is_object() || !p.contains(key)) return out;
    const Json& v = p[key];
    if (v.is_string()) { out.push_back(v.get<std::string>()); return out; }
    if (!v.is_array()) throw ApiError("invalid_params", std::string("'") + key + "' must be a string or an array of strings");
    for (auto& e : v) {
        if (!e.is_string()) throw ApiError("invalid_params", std::string("'") + key + "' must hold strings");
        out.push_back(e.get<std::string>());
    }
    return out;
}

Json opt(const std::optional<int64_t>& v) { return v ? Json(*v) : Json(nullptr); }
Json opt(const std::optional<double>& v) { return v ? Json(*v) : Json(nullptr); }
Json opt(const std::optional<std::string>& v) { return v ? Json(*v) : Json(nullptr); }

// --- the schema --------------------------------------------------------------------------

const char* kSchema = R"SQL(
CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);

CREATE TABLE path_location(
  id INTEGER PRIMARY KEY,
  uuid TEXT NOT NULL UNIQUE,
  base TEXT NOT NULL CHECK (base IN ('absolute', 'library', 'origin')),
  root TEXT NOT NULL DEFAULT '',
  path TEXT NOT NULL DEFAULT '',
  volume TEXT,
  relinked_dir TEXT,
  origin TEXT NOT NULL DEFAULT 'local',
  origin_key TEXT,
  origin_state TEXT NOT NULL DEFAULT 'present',
  UNIQUE (origin, origin_key));

CREATE TABLE image(
  id INTEGER PRIMARY KEY,
  uuid TEXT NOT NULL UNIQUE,
  location_id INTEGER NOT NULL REFERENCES path_location(id),
  file_name TEXT NOT NULL,
  display_name TEXT,
  kind TEXT NOT NULL DEFAULT 'other',
  inside_library INTEGER NOT NULL DEFAULT 0,
  width INTEGER, height INTEGER, file_size INTEGER,
  captured_local REAL, imported_at REAL,
  camera_make TEXT, camera_model TEXT, lens TEXT, iso INTEGER,
  aperture REAL, shutter REAL, focal_length REAL, exposure_comp TEXT,
  gps_lat TEXT, gps_lon TEXT, gps_alt TEXT,
  origin_trashed INTEGER NOT NULL DEFAULT 0,
  trashed INTEGER,
  previous_location_id INTEGER REFERENCES path_location(id),
  origin TEXT NOT NULL DEFAULT 'local',
  origin_key TEXT,
  origin_state TEXT NOT NULL DEFAULT 'present',
  added_at REAL NOT NULL,
  UNIQUE (origin, origin_key));
CREATE INDEX image_location ON image(location_id, file_name);

CREATE TABLE variant(
  id INTEGER PRIMARY KEY,
  uuid TEXT NOT NULL UNIQUE,
  image_id INTEGER NOT NULL REFERENCES image(id),
  position INTEGER NOT NULL,
  origin_rating INTEGER, origin_color_tag INTEGER,
  origin_meta TEXT, origin_geometry TEXT, origin_modified INTEGER,
  rating INTEGER, color_tag INTEGER,
  origin TEXT NOT NULL DEFAULT 'local',
  origin_key TEXT,
  origin_state TEXT NOT NULL DEFAULT 'present',
  created_at REAL NOT NULL,
  UNIQUE (origin, origin_key));
CREATE INDEX variant_image ON variant(image_id, position);

CREATE TABLE edit(
  variant_id INTEGER PRIMARY KEY REFERENCES variant(id),
  json TEXT NOT NULL,
  revision INTEGER NOT NULL,
  modified_at REAL NOT NULL);

CREATE TABLE collection(
  id INTEGER PRIMARY KEY,
  uuid TEXT NOT NULL UNIQUE,
  parent_id INTEGER REFERENCES collection(id),
  kind TEXT NOT NULL,
  name TEXT NOT NULL DEFAULT '',
  position INTEGER,
  folder_location_id INTEGER REFERENCES path_location(id),
  criteria TEXT,
  criteria_format TEXT,
  origin TEXT NOT NULL DEFAULT 'local',
  origin_key TEXT,
  origin_state TEXT NOT NULL DEFAULT 'present',
  origin_entity TEXT,
  created_at REAL NOT NULL,
  UNIQUE (origin, origin_key));
CREATE INDEX collection_parent ON collection(parent_id);

CREATE TABLE collection_image(
  collection_id INTEGER NOT NULL REFERENCES collection(id) ON DELETE CASCADE,
  image_id INTEGER NOT NULL REFERENCES image(id),
  position INTEGER,
  origin TEXT NOT NULL DEFAULT 'local',
  PRIMARY KEY (collection_id, image_id));
CREATE INDEX collection_image_image ON collection_image(image_id);

CREATE TABLE keyword(
  id INTEGER PRIMARY KEY,
  uuid TEXT NOT NULL UNIQUE,
  name TEXT NOT NULL,
  parent_id INTEGER REFERENCES keyword(id),
  origin TEXT NOT NULL DEFAULT 'local',
  origin_key TEXT,
  origin_state TEXT NOT NULL DEFAULT 'present',
  UNIQUE (origin, origin_key));

CREATE TABLE sync_log(id INTEGER PRIMARY KEY, at REAL NOT NULL, report TEXT NOT NULL);

CREATE TABLE session_folder(
  role TEXT PRIMARY KEY CHECK (role IN ('capture', 'selects', 'output', 'trash')),
  location_id INTEGER NOT NULL REFERENCES path_location(id));

CREATE TABLE fs_intent(
  id INTEGER PRIMARY KEY,
  op TEXT NOT NULL,
  image_id INTEGER NOT NULL REFERENCES image(id),
  from_path TEXT NOT NULL,
  to_path TEXT NOT NULL,
  to_location_id INTEGER NOT NULL REFERENCES path_location(id),
  at REAL NOT NULL);
)SQL";

/// Schema 1 -> 2 (spklib 0.2.0), run on a new library after kSchema and on an
/// old one when it is opened:
///  - `collection.origin_created_at`: Capture One's ZDATECREATED (a Recent
///    Imports album's import time);
///  - `image.described_at`: when the app said what the file's header holds
///    (`images.describe`). NULL is a file a folder sync found and nobody has
///    read yet; the helper never opens an image itself;
///  - `watched_folder`: referenced folders kept in step by `folders.sync`;
///  - `variant_keyword`: keywords as rows, for the keyword facet and filter.
///    Capture One's come from ZCONTENT_KEYWORDS, split.
const char* kSchema2 = R"SQL(
ALTER TABLE collection ADD COLUMN origin_created_at REAL;
ALTER TABLE image ADD COLUMN described_at REAL;
UPDATE image SET described_at = added_at
  WHERE origin = 'capture_one' OR captured_local IS NOT NULL OR width IS NOT NULL OR camera_model IS NOT NULL;
CREATE TABLE watched_folder(
  id INTEGER PRIMARY KEY,
  uuid TEXT NOT NULL UNIQUE,
  location_id INTEGER NOT NULL UNIQUE REFERENCES path_location(id),
  recursive INTEGER NOT NULL DEFAULT 1,
  skip TEXT,
  added_at REAL NOT NULL,
  synced_at REAL,
  last_report TEXT);
CREATE TABLE variant_keyword(
  variant_id INTEGER NOT NULL REFERENCES variant(id),
  keyword TEXT NOT NULL,
  origin TEXT NOT NULL DEFAULT 'local',
  PRIMARY KEY (variant_id, keyword, origin));
CREATE INDEX variant_keyword_keyword ON variant_keyword(keyword, variant_id);
CREATE INDEX image_captured ON image(captured_local);
)SQL";

/// Schema 2 -> 3 (spklib 0.3.0): a SpektraLab catalog copied from a Capture
/// One catalog (`capture_one.copy`) remembers where each row came from.
///  - `copy_source`: per copied row, Capture One's key (its UUID; its Z_PK
///    for locations and keywords), the row it became (by uuid, which is never
///    reused, unlike a rowid), and the *baseline*: the values Capture One had
///    at the copy or the last update, which `capture_one.update` compares
///    against. `removed` is set when an update found the row gone from
///    Capture One and marked it. A row SpektraLab deleted keeps its entry, as
///    a tombstone, so an update does not bring it back.
///  - `copy_member`: album memberships as Capture One had them, by keys.
/// The rows themselves are ordinary `origin = 'local'` rows: `origin_key`
/// stays what it was, Capture One's key on `origin = 'capture_one'` rows only.
const char* kSchema3 = R"SQL(
CREATE TABLE copy_source(
  tbl TEXT NOT NULL CHECK (tbl IN ('path_location', 'image', 'variant', 'collection', 'keyword')),
  key TEXT NOT NULL,
  row_uuid TEXT NOT NULL,
  base TEXT NOT NULL,
  removed INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (tbl, key));
CREATE INDEX copy_source_row ON copy_source(tbl, row_uuid);
CREATE TABLE copy_member(
  album_key TEXT NOT NULL,
  image_key TEXT NOT NULL,
  PRIMARY KEY (album_key, image_key));
)SQL";

// Existing libraries stay at schema 3 until the user opts in. Older scanners
// cannot honour exclusions, so they must refuse to open a library that has them.
const char* kSchema4 = R"SQL(
CREATE TABLE scan_exclusion(identity TEXT PRIMARY KEY);

ALTER TABLE variant ADD COLUMN rejected INTEGER NOT NULL DEFAULT 0;
ALTER TABLE image ADD COLUMN clock_offset INTEGER NOT NULL DEFAULT 0;
)SQL";

// A schema-3 user can put an image in Trash before choosing to upgrade.
// This optional cache is inert for old clients. Only a confirmed schema-4
// operation is allowed to turn its entries into durable exclusions.
const char* kIdentityCache =
    "CREATE TABLE IF NOT EXISTS image_identity(image_id INTEGER PRIMARY KEY REFERENCES image(id) ON DELETE CASCADE,"
    " identity TEXT NOT NULL)";

// Cache a volume UUID for one request only. st_dev can be reused after an
// unmount, and different volumes can have identical inode and creation times.
struct ScanIdentity {
    std::map<dev_t, std::string> volumes;
    std::string operator()(const std::string& path) {
        struct stat st {};
        if (::stat(path.c_str(), &st) != 0) return {};
        return key(path, st);
    }
    std::string key(const std::string& path, const struct stat& st) {
        if (!S_ISREG(st.st_mode) || !st.st_ino || !st.st_birthtimespec.tv_sec) return {};
        auto it = volumes.find(st.st_dev);
        if (it == volumes.end()) {
            struct statfs mount {};
            if (::statfs(path.c_str(), &mount) != 0) return {};
            struct attrlist attrs {};
            attrs.bitmapcount = ATTR_BIT_MAP_COUNT;
            attrs.volattr = ATTR_VOL_INFO | ATTR_VOL_UUID;
            struct { uint32_t size; uuid_t uuid; } value {};
            if (::getattrlist(mount.f_mntonname, &attrs, &value, sizeof(value), 0) != 0 ||
                value.size != sizeof(value) || uuid_is_null(value.uuid)) return {};
            uuid_string_t uuid;
            uuid_unparse_lower(value.uuid, uuid);
            it = volumes.emplace(st.st_dev, uuid).first;
        }
        const auto birth = st.st_birthtimespec;
        return it->second + "/" + std::to_string(st.st_ino) + "/" + std::to_string(birth.tv_sec) + "/" + std::to_string(birth.tv_nsec);
    }
};

/// A UTC instant, "2025-11-05T04:39:00Z" or with an offset ("+08:00"); a
/// time without a zone is read as UTC.
std::optional<double> parse_utc(const std::string& s) {
    int y, mo, d, h = 0, mi = 0, n = 0;
    double sec = 0;
    if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%lf%n", &y, &mo, &d, &h, &mi, &sec, &n) < 5 || n == 0) return std::nullopt;
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    double t = double(timegm(&tm)) + sec;
    std::string zone = s.substr(size_t(n));
    if (zone.empty() || zone == "Z") return t;
    int zh = 0, zm = 0;
    if ((zone[0] == '+' || zone[0] == '-') && std::sscanf(zone.c_str() + 1, "%d:%d", &zh, &zm) >= 1) {
        double off = zh * 3600.0 + zm * 60.0;
        return zone[0] == '+' ? t - off : t + off;
    }
    return std::nullopt;
}

/// Capture One's ZCONTENT_KEYWORDS as separate keywords. The separator is not
/// documented and no catalog at hand uses one: commas,
/// semicolons and line breaks all split, a hierarchy's '|' does not.
std::vector<std::string> split_keywords(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&] {
        size_t a = cur.find_first_not_of(" \t"), b = cur.find_last_not_of(" \t");
        if (a != std::string::npos) {
            std::string k = cur.substr(a, b - a + 1);
            if (std::find(out.begin(), out.end(), k) == out.end()) out.push_back(k);
        }
        cur.clear();
    };
    for (char c : text) {
        if (c == ',' || c == ';' || c == '\n' || c == '\r') flush();
        else cur += c;
    }
    flush();
    return out;
}

/// A folder the walk does not go into: another library, or a photo
/// application's package. Their pictures are theirs.
bool is_library_package(const fs::path& p) {
    std::string e = p.extension().string();
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e == ".cocatalog" || e == ".spkcatalog" || e == ".photoslibrary" || e == ".lrlibrary" || e == ".lrdata" ||
           e == ".app" || e == ".aplibrary" || e == ".migratedphotolibrary";
}

// --- upserting origin rows ---------------------------------------------------------------

using Val = std::variant<std::monostate, int64_t, double, std::string>;

Val v(const std::optional<int64_t>& x) { return x ? Val(*x) : Val(); }
Val v(const std::optional<double>& x) { return x ? Val(*x) : Val(); }
Val v(const std::optional<std::string>& x) { return x ? Val(*x) : Val(); }
Val v(const std::string& x) { return Val(x); }
Val v(int64_t x) { return Val(x); }
Val v(bool x) { return Val(int64_t(x)); }

void bind_val(Stmt& s, int i, const Val& x) {
    std::visit([&](auto&& a) {
        using T = std::decay_t<decltype(a)>;
        if constexpr (std::is_same_v<T, std::monostate>) s.bind(i, nullptr);
        else s.bind(i, a);
    }, x);
}

/// One origin table's sync: update a row only when a value differs, insert
/// when it is new, and say which of the three happened.
class Upserter {
public:
    enum Status { Added, Updated, Unchanged };

    Upserter(Db& db, const std::string& table, std::vector<std::string> cols, std::vector<std::string> insert_only)
        : cols_(std::move(cols)), insert_only_(std::move(insert_only)),
          upd_(db.prepare(update_sql(table))), sel_(db.prepare("SELECT id FROM " + table +
                                                              " WHERE origin='capture_one' AND origin_key=?1")),
          ins_(db.prepare(insert_sql(table))), db_(db) {}

    std::pair<int64_t, Status> put(const std::string& key, const std::string& uuid, const std::vector<Val>& vals,
                                   const std::vector<Val>& insert_vals = {}) {
        const int n = static_cast<int>(cols_.size());
        for (int i = 0; i < n; ++i) bind_val(upd_, i + 1, vals[size_t(i)]);
        upd_.bind(n + 1, key);
        upd_.run();
        Status st = db_.changes() > 0 ? Updated : Unchanged;
        sel_.bind(1, key);
        if (sel_.step()) {
            int64_t id = sel_.i64(0);
            sel_.reset();
            return {id, st};
        }
        sel_.reset();
        ins_.bind(1, uuid).bind(2, key);
        for (int i = 0; i < n; ++i) bind_val(ins_, 3 + i, vals[size_t(i)]);
        for (size_t i = 0; i < insert_only_.size(); ++i) bind_val(ins_, 3 + n + int(i), insert_vals[i]);
        ins_.run();
        return {db_.last_insert_id(), Added};
    }

private:
    std::string update_sql(const std::string& t) const {
        std::string set, same;
        for (size_t i = 0; i < cols_.size(); ++i) {
            std::string p = "?" + std::to_string(i + 1);
            set += (i ? ", " : "") + cols_[i] + " = " + p;
            same += cols_[i] + " IS " + p + " AND ";
        }
        std::string k = "?" + std::to_string(cols_.size() + 1);
        return "UPDATE " + t + " SET " + set + ", origin_state = 'present' WHERE origin = 'capture_one' AND origin_key = " +
               k + " AND NOT (" + same + "origin_state = 'present')";
    }
    std::string insert_sql(const std::string& t) const {
        std::string c = "uuid, origin, origin_key", q = "?1, 'capture_one', ?2";
        int i = 3;
        for (auto& col : cols_) { c += ", " + col; q += ", ?" + std::to_string(i++); }
        for (auto& col : insert_only_) { c += ", " + col; q += ", ?" + std::to_string(i++); }
        return "INSERT INTO " + t + " (" + c + ") VALUES (" + q + ")";
    }

    std::vector<std::string> cols_, insert_only_;
    Stmt upd_, sel_, ins_;
    Db& db_;
};

struct Tally {
    int64_t added = 0, updated = 0, unchanged = 0, removed = 0;
    void note(Upserter::Status s) { (s == Upserter::Added ? added : s == Upserter::Updated ? updated : unchanged)++; }
    Json to_json() const { return {{"added", added}, {"updated", updated}, {"unchanged", unchanged}, {"removed", removed}}; }
};

/// Mark origin rows the source no longer has. `seen` holds row ids.
int64_t mark_removed(Db& db, const std::string& table, const std::set<int64_t>& seen) {
    db.exec("CREATE TEMP TABLE IF NOT EXISTS seen_ids(id INTEGER PRIMARY KEY)");
    db.exec("DELETE FROM seen_ids");
    {
        auto ins = db.prepare("INSERT INTO seen_ids(id) VALUES (?)");
        for (int64_t id : seen) { ins.bind(1, id); ins.run(); }
    }
    db.exec("UPDATE " + table + " SET origin_state = 'removed' WHERE origin = 'capture_one' AND origin_state = 'present'"
            " AND id NOT IN (SELECT id FROM seen_ids)");
    return db.changes();
}

}  // namespace

// --- location cache ------------------------------------------------------------------------

struct Library::LocationCache {
    std::unordered_map<int64_t, std::string> dir;            // id -> resolved absolute folder
    std::unordered_map<std::string, std::vector<int64_t>> by_dir;  // nfc(folder) -> ids
};

// Columns starting at index are base, root, path and relinked_dir.
static std::string location_dir(Stmt& row, int index, const std::string& library, const std::string& package) {
    const auto base = row.text(index), root = row.text(index + 1), path = row.text(index + 2);
    if (base == "library") return join_path(library, path);
    if (base == "origin") return join_path(package, path);
    return row.is_null(index + 3) ? join_path(root.empty() ? "/" : root, path) : row.text(index + 3);
}

void Library::build_location_cache() {
    auto cache = std::make_shared<LocationCache>();
    std::string lib = path_;
    std::string pkg = origin_package();
    auto s = db_.prepare("SELECT id, base, root, path, relinked_dir FROM path_location");
    while (s.step()) {
        std::string dir = location_dir(s, 1, lib, pkg);
        cache->dir[s.i64(0)] = dir;
        cache->by_dir[nfc(dir)].push_back(s.i64(0));
    }
    locations_ = cache;
}

std::string Library::resolve_location(int64_t id) {
    if (!locations_) build_location_cache();
    auto it = locations_->dir.find(id);
    return it == locations_->dir.end() ? std::string() : it->second;
}

// --- create / open -------------------------------------------------------------------------

Library::~Library() = default;

void Library::lock_session() {
    // One SpektraLab at a time per session: the folder may be on a shared or
    // removable disk, and two writers moving files is the one way a session
    // can lose a photograph. SQLite's exclusive locking mode holds the
    // database's lock from the first write until the connection closes, so
    // the guard lives in the one file the session already has. (An flock on
    // the same file collides with Apple's SQLite build: measured.)
    db_.exec("PRAGMA locking_mode = EXCLUSIVE");
    sqlite3_busy_timeout(db_.raw(), 250);
    try {
        db_.exec("BEGIN EXCLUSIVE");
        db_.exec("COMMIT");
    } catch (const DbError& e) {
        sqlite3_busy_timeout(db_.raw(), 5000);
        if (e.code == SQLITE_BUSY || e.code == SQLITE_LOCKED) throw ApiError("in_use", "the session is open in another SpektraLab");
        throw;
    }
    sqlite3_busy_timeout(db_.raw(), 5000);
}

Library::Library(std::string path, std::string kind, Db db)
    : path_(std::move(path)), kind_(std::move(kind)), db_(std::move(db)) {
    db_.exec("PRAGMA foreign_keys = ON");
    // A catalog lives in Application Support: WAL. A session is a folder the
    // user carries between disks and machines, so it keeps everything in its
    // one database file -- no -wal/-shm to leave behind (SESSION-DESIGN.md).
    db_.exec(kind_ == "session" ? "PRAGMA journal_mode = DELETE" : "PRAGMA journal_mode = WAL");
    db_.exec(kind_ == "session" ? "PRAGMA synchronous = FULL" : "PRAGMA synchronous = NORMAL");
}

std::string Library::database_path(const std::string& path, const std::string& kind) {
    if (kind == "session") return (fs::path(path) / (fs::path(path).filename().string() + ".spksession")).string();
    return (fs::path(path) / kCatalogDb).string();
}

std::unique_ptr<Library> Library::create(const std::string& path_in, const std::string& kind, const Json& options) {
    if (kind != "catalog" && kind != "session") throw ApiError("invalid_params", "kind must be 'catalog' or 'session'");
    fs::path p = fs::absolute(fs::path(path_in)).lexically_normal();
    if (p.filename().empty()) p = p.parent_path();
    if (kind == "catalog" && p.extension() != ".spkcatalog") p += ".spkcatalog";
    std::error_code ec;
    if (fs::exists(p, ec)) {
        if (!fs::is_directory(p, ec)) throw ApiError("exists", "a file is in the way: " + p.string());
        if (fs::exists(database_path(p.string(), kind), ec)) throw ApiError("exists", "a library already exists at " + p.string());
    }
    fs::create_directories(p);
    std::string dbp = database_path(p.string(), kind);
    Db db(dbp, Db::Mode::Create);
    std::unique_ptr<Library> lib(new Library(p.string(), kind, std::move(db)));
    {
        Transaction t(lib->db_);
        lib->db_.exec(kSchema);
        lib->db_.exec(kSchema2);
        lib->db_.exec(kSchema3);
        lib->db_.exec(kSchema4);
        lib->db_.exec(kIdentityCache);
        std::string name = options.is_object() && options.contains("name") && options["name"].is_string()
                               ? options["name"].get<std::string>()
                               : p.stem().string();
        lib->set_meta_value("format", "spklib.library");
        lib->set_meta_value("schema_version", std::to_string(kSchemaVersion));
        lib->set_meta_value("uuid", new_uuid());
        lib->set_meta_value("kind", kind);
        lib->set_meta_value("name", name);
        lib->set_meta_value("created_at", std::to_string(now_unix()));
        lib->set_meta_value("origin_kind", "none");
        // A Capture One mirror takes its tree from Capture One (`capture_one.link`
        // creates it with `mirror`); SpektraLab's own library has its own.
        if (!(options.is_object() && options.value("mirror", false))) lib->ensure_system_collections();
        t.commit();
    }
    if (kind == "session") {
        // The session's working folders, as Capture One lays them out
        // (docs/SESSION-DESIGN.md §3.1). Their roles live in the database, so
        // a renamed folder keeps its role.
        Json names = options.is_object() && options.contains("folders") ? options["folders"] : Json::object();
        Transaction t(lib->db_);
        for (auto [role, def] : std::vector<std::pair<const char*, const char*>>{
                 {"capture", "Capture"}, {"selects", "Selects"}, {"output", "Output"}, {"trash", "Trash"}}) {
            std::string name = names.is_object() && names.contains(role) && names[role].is_string() ? names[role].get<std::string>() : def;
            fs::create_directories(p / name);
            int64_t loc = lib->ensure_location((p / name).string());
            auto s = lib->db_.prepare("INSERT INTO session_folder(role, location_id) VALUES (?, ?)");
            s.bind(1, role).bind(2, loc);
            s.run();
        }
        t.commit();
        lib->lock_session();
    }
    return lib;
}

std::pair<std::string, std::string> Library::locate(const std::string& path_in) {
    fs::path p = fs::absolute(fs::path(path_in)).lexically_normal();
    if (p.filename().empty()) p = p.parent_path();
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) p = p.parent_path();
    if (fs::is_regular_file(database_path(p.string(), "catalog"), ec)) return {p.string(), "catalog"};
    if (fs::is_regular_file(database_path(p.string(), "session"), ec)) return {p.string(), "session"};
    // A session folder that was renamed keeps its old database name: the one
    // .spksession inside is the session (SESSION-DESIGN.md §3.1).
    std::vector<fs::path> found;
    for (auto& e : fs::directory_iterator(p, ec))
        if (e.path().extension() == ".spksession") found.push_back(e.path());
    if (found.size() == 1) {
        fs::rename(found[0], database_path(p.string(), "session"), ec);
        if (!ec) return {p.string(), "session"};
    }
    if (found.size() > 1) throw ApiError("ambiguous", "more than one .spksession in " + p.string());
    throw ApiError("not_found", "no SpektraLab library at " + p.string());
}

std::unique_ptr<Library> Library::open(const std::string& path_in) {
    auto [dir, kind] = locate(path_in);
    fs::path p(dir);
    Db db(database_path(p.string(), kind), Db::Mode::ReadWrite);
    // A session held by another SpektraLab answers BUSY to the very first
    // statement; ask briefly and call it what it is.
    if (kind == "session") sqlite3_busy_timeout(db.raw(), 250);
    try {
        std::unique_ptr<Library> lib(new Library(p.string(), kind, std::move(db)));
        if (!lib->db_.has_table("meta") || lib->meta("format") != "spklib.library")
            throw ApiError("unsupported", "not a SpektraLab library: " + p.string());
        lib->migrate();
        if (kind == "session") {
            lib->lock_session();
            lib->reconcile_intents();
        }
        return lib;
    } catch (const DbError& e) {
        if (kind == "session" && (e.code == SQLITE_BUSY || e.code == SQLITE_LOCKED))
            throw ApiError("in_use", "the session is open in another SpektraLab");
        throw;
    }
}

void Library::migrate() {
    int v = std::stoi(meta("schema_version", "0"));
    if (v > kSchemaVersion)
        throw ApiError("unsupported", "library schema " + std::to_string(v) + " is newer than this SDK (" +
                                          std::to_string(kSchemaVersion) + ")");
    if (v < 2) {
        Transaction t(db_);
        db_.exec(kSchema2);
        set_meta_value("schema_version", "2");
        if (meta("origin_kind", "none") == "none") ensure_system_collections();
        t.commit();
    }
    if (v < 3) {
        Transaction t(db_);
        db_.exec(kSchema3);
        set_meta_value("schema_version", "3");
        t.commit();
    }
}

Json Library::upgrade() {
    require_own_library();
    Transaction t(db_);
    if (meta("schema_version") == "3") {
        db_.exec(kSchema4);
        // Never reconstruct a legacy identity from the path at upgrade time.
        // It may already name a different photograph.
        db_.exec(kIdentityCache);
        set_meta_value("schema_version", "4");
    }
    t.commit();
    return {{"schema_version", 4}};
}

void Library::ensure_system_collections() {
    // The Library tool's fixed rows, as a Capture One catalog has them: a
    // root, All Images, Recent Imports (each import an album under it),
    // Trash, and in a catalog "In Catalog" (files stored inside it). Their
    // role is their kind; the names are English placeholders the app
    // replaces with its own words.
    auto has = db_.prepare("SELECT id FROM collection WHERE kind = 'root' AND origin = 'local'");
    if (has.step()) return;
    double now = now_unix();
    auto ins = db_.prepare("INSERT INTO collection(uuid, parent_id, kind, name, position, created_at) VALUES (?, ?, ?, ?, ?, ?)");
    ins.bind(1, new_uuid()).bind(2, nullptr).bind(3, "root").bind(4, "root").bind(5, int64_t(0)).bind(6, now);
    ins.run();
    int64_t root = db_.last_insert_id();
    std::vector<std::pair<const char*, const char*>> rows = {
        {"all_images", "All Images"}, {"recent_imports", "Recent Imports"}, {"trash", "Trash"}};
    if (kind_ == "catalog") rows.push_back({"in_library", "In Catalog"});
    int64_t pos = 1;
    for (auto& [k, n] : rows) {
        ins.reset();
        ins.bind(1, new_uuid()).bind(2, root).bind(3, k).bind(4, n).bind(5, pos++).bind(6, now);
        ins.run();
    }
}

void Library::require_own_library() {
    if (meta("origin_kind", "none") != "none")
        throw ApiError("read_only", "this library mirrors a Capture One catalog; its folders are Capture One's");
}

std::string Library::meta(const std::string& key, const std::string& fallback) {
    auto s = db_.prepare("SELECT value FROM meta WHERE key=?");
    s.bind(1, key);
    return s.step() ? s.text(0) : fallback;
}

void Library::set_meta_value(const std::string& key, const std::string& value) {
    auto s = db_.prepare("INSERT INTO meta(key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value");
    s.bind(1, key).bind(2, value);
    s.run();
}

std::string Library::uuid() { return meta("uuid"); }
std::string Library::origin_package() {
    // A mirror's in-catalog images are in the package it mirrors; a copy's
    // are in the package it was copied from (they are Capture One's files),
    // which an update with a new `source` moves.
    std::string p = meta("origin_path");
    if (!p.empty()) return p;
    std::string cf = meta("copied_from");
    return cf.empty() ? std::string() : Json::parse(cf).value("path", std::string());
}

Json Library::copied_from() {
    std::string cf = meta("copied_from");
    if (cf.empty()) return nullptr;
    Json j = Json::parse(cf);
    Json out;
    out["kind"] = j.value("kind", std::string("capture_one.catalog"));
    out["path"] = j.value("path", std::string());
    out["database"] = j.value("database", std::string());
    out["document_uuid"] = j.value("document_uuid", std::string());
    out["format"] = j.value("format", std::string());
    out["fingerprint"] = j.contains("fingerprint") ? j["fingerprint"] : Json(nullptr);
    out["copied_at"] = j.contains("copied_at") && j["copied_at"].is_number() ? Json(iso(j["copied_at"].get<double>(), true)) : Json(nullptr);
    out["updated_at"] = j.contains("updated_at") && j["updated_at"].is_number() ? Json(iso(j["updated_at"].get<double>(), true)) : Json(nullptr);
    return out;
}

Json Library::info() {
    Json j;
    j["uuid"] = uuid();
    j["kind"] = kind_;
    j["name"] = meta("name");
    j["path"] = path_;
    j["database"] = database_path(path_, kind_);
    j["schema_version"] = std::stoi(meta("schema_version", "0"));
    j["created_at"] = iso(std::stod(meta("created_at", "0")), true);
    Json origin;
    origin["kind"] = meta("origin_kind", "none");
    if (origin["kind"] != "none") {
        origin["path"] = meta("origin_path");
        origin["database"] = meta("origin_database");
        origin["document_uuid"] = meta("origin_document_uuid");
        origin["format"] = meta("origin_format");
        std::string synced = meta("origin_synced_at");
        origin["synced_at"] = synced.empty() ? Json(nullptr) : Json(iso(std::stod(synced), true));
        std::string fp = meta("origin_fingerprint");
        origin["fingerprint"] = fp.empty() ? Json(nullptr) : Json::parse(fp);
        origin["write_back"] = false;
    }
    j["origin"] = origin;
    j["copied_from"] = copied_from();
    Json counts;
    for (auto [name, sql] : std::vector<std::pair<const char*, const char*>>{
             {"images", "SELECT count(*) FROM image WHERE origin_state='present'"},
             {"variants", "SELECT count(*) FROM variant WHERE origin_state='present'"},
             {"collections", "SELECT count(*) FROM collection WHERE origin_state='present'"},
             {"edits", "SELECT count(*) FROM edit"},
             {"removed_images", "SELECT count(*) FROM image WHERE origin_state='removed'"}}) {
        auto s = db_.prepare(sql);
        s.step();
        counts[name] = s.i64(0);
    }
    j["counts"] = counts;
    return j;
}

// --- Capture One -----------------------------------------------------------------------------

Json Library::link_capture_one(const std::string& source, const Json& options) {
    if (kind_ != "catalog") throw ApiError("invalid_params", "a Capture One catalog links to a SpektraLab catalog, not a session");
    if (meta("origin_kind", "none") != "none") throw ApiError("exists", "this library already links " + meta("origin_path"));
    c1::Located loc = c1::locate(source);
    if (fs::path(loc.database).extension() == ".cosessiondb")
        throw ApiError("unsupported", "linking a Capture One session waits for its schema to be verified (SESSION-DESIGN.md §6); "
                                      "capture_one.probe reads it");
    {
        Transaction t(db_);
        set_meta_value("origin_kind", "capture_one.catalog");
        set_meta_value("origin_path", loc.package);
        set_meta_value("origin_database", loc.database);
        t.commit();
    }
    Json o = options.is_object() ? options : Json::object();
    o["force"] = true;
    return sync(o);
}

Json Library::sync(const Json& options) {
    if (meta("origin_kind", "none") != "capture_one.catalog")
        throw ApiError("invalid_params", meta("copied_from").empty() ? "this library links no Capture One catalog"
                                                                     : "this library is a copy; capture_one.update updates it");
    bool force = options.is_object() && options.value("force", false);
    // The package may have moved since the link: an explicit `source` points
    // at its new place, and the document UUID check below proves it is the
    // same catalog.
    std::string package = meta("origin_path");
    if (options.is_object() && options.contains("source") && options["source"].is_string()) package = options["source"].get<std::string>();
    c1::Located loc;
    try {
        loc = c1::locate(package);
    } catch (const std::exception& e) {
        throw ApiError("not_found", std::string("the Capture One catalog is not reachable: ") + e.what());
    }
    c1::Fingerprint fp = c1::fingerprint(loc.database);
    std::string last = meta("origin_fingerprint");
    if (!force && !last.empty() && c1::Fingerprint::from_json(Json::parse(last)) == fp && package == meta("origin_path")) {
        return {{"skipped", true}, {"reason", "unchanged since the last sync"}, {"fingerprint", fp.to_json()}};
    }

    auto t0 = std::chrono::steady_clock::now();
    std::string scratch = options.is_object() && options.contains("scratch") && options["scratch"].is_string()
                              ? options["scratch"].get<std::string>()
                              : (fs::temp_directory_path() / ("spklib-snapshot-" + new_uuid())).string();
    c1::Snapshot snap;
    try {
        snap = c1::take_snapshot(loc.database, scratch);
    } catch (const c1::SourceBusy& e) {
        std::error_code ec;
        fs::remove_all(scratch, ec);
        throw ApiError("source_busy", e.what());
    }
    c1::Catalog cat;
    try {
        cat = c1::read(snap.path);
    } catch (const std::exception& e) {
        std::error_code ec;
        fs::remove_all(scratch, ec);
        throw ApiError("unsupported", e.what());
    }
    std::error_code ec;
    fs::remove_all(scratch, ec);
    auto t_read = std::chrono::steady_clock::now();

    std::string known = meta("origin_document_uuid");
    if (!known.empty() && known != cat.document_uuid)
        throw ApiError("conflict", "a different Capture One catalog is at " + loc.package + " (document " + cat.document_uuid +
                                       ", this library links " + known + ")");

    Json report;
    std::vector<std::string> warnings = cat.warnings;
    const double now = now_unix();
    {
        Transaction t(db_);

        // Locations. Capture One's own primary key is the only identity a
        // location has; it is stable for the life of the catalog file.
        Tally tl;
        std::map<int64_t, int64_t> loc_id;
        std::set<int64_t> seen;
        {
            Upserter up(db_, "path_location", {"base", "root", "path", "volume"}, {});
            for (auto& l : cat.locations) {
                auto [id, st] = up.put(std::to_string(l.pk), new_uuid(),
                                       {v(std::string(l.relative ? "origin" : "absolute")), v(l.mac_root),
                                        v(l.relative_path), v(l.volume)});
                tl.note(st);
                loc_id[l.pk] = id;
                seen.insert(id);
            }
        }
        tl.removed = mark_removed(db_, "path_location", seen);
        report["locations"] = tl.to_json();

        Tally ti;
        std::map<int64_t, int64_t> img_id;
        seen.clear();
        {
            Upserter up(db_, "image",
                        {"location_id", "file_name", "display_name", "kind", "inside_library", "width", "height",
                         "file_size", "captured_local", "imported_at", "camera_make", "camera_model", "lens", "iso",
                         "aperture", "shutter", "focal_length", "exposure_comp", "gps_lat", "gps_lon", "gps_alt",
                         "origin_trashed"},
                        {"added_at"});
            for (auto& im : cat.images) {
                auto l = loc_id.find(im.location);
                if (l == loc_id.end()) {
                    warnings.push_back("image " + im.uuid + " (" + im.file_name + ") has no location; skipped");
                    continue;
                }
                auto [id, st] = up.put(im.uuid, im.uuid,
                                       {v(l->second), v(im.file_name), v(im.display_name), v(im.kind),
                                        v(im.inside_catalog), v(im.width), v(im.height), v(im.file_size),
                                        v(im.captured_local), v(im.imported_at), v(im.camera_make),
                                        v(im.camera_model), v(im.lens), v(im.iso), v(im.aperture), v(im.shutter),
                                        v(im.focal_length), v(im.exposure_comp), v(im.gps_lat), v(im.gps_lon),
                                        v(im.gps_alt), v(im.trashed)},
                                       {Val(now)});
                ti.note(st);
                img_id[im.pk] = id;
                seen.insert(id);
            }
        }
        ti.removed = mark_removed(db_, "image", seen);
        report["images"] = ti.to_json();

        Tally tv;
        seen.clear();
        std::vector<std::pair<int64_t, std::string>> variant_keywords;
        {
            Upserter up(db_, "variant",
                        {"image_id", "position", "origin_rating", "origin_color_tag", "origin_meta", "origin_geometry",
                         "origin_modified"},
                        {"created_at"});
            for (auto& va : cat.variants) {
                auto im = img_id.find(va.image);
                if (im == img_id.end()) continue;  // its image was skipped above
                auto [id, st] = up.put(va.uuid, va.uuid,
                                       {v(im->second), v(va.position), v(va.rating), v(va.color_tag),
                                        va.meta.empty() ? Val() : Val(va.meta.dump()),
                                        va.geometry.empty() ? Val() : Val(va.geometry.dump()), v(va.modified)},
                                       {Val(now)});
                tv.note(st);
                seen.insert(id);
                if (va.meta.contains("keywords") && va.meta["keywords"].is_string())
                    variant_keywords.emplace_back(id, va.meta["keywords"].get<std::string>());
            }
        }
        tv.removed = mark_removed(db_, "variant", seen);
        report["variants"] = tv.to_json();

        // Keywords are Capture One's, so they are replaced whole, as rows
        // the keyword facet and filter can count.
        db_.exec("DELETE FROM variant_keyword WHERE origin = 'capture_one'");
        {
            auto ins = db_.prepare("INSERT OR IGNORE INTO variant_keyword(variant_id, keyword, origin) VALUES (?, ?, 'capture_one')");
            int64_t n = 0;
            for (auto& [vid, text] : variant_keywords)
                for (auto& k : split_keywords(text)) { ins.bind(1, vid).bind(2, k); ins.run(); ++n; }
            report["variant_keywords"] = n;
        }

        // Collections, then their parents once every row has an id.
        Tally tc;
        std::map<int64_t, int64_t> col_id;
        std::map<int64_t, const c1::Collection*> by_pk;
        seen.clear();
        // The root and the virtual collections are named in the UI's
        // language ("全部图像", "最近导入"); their role comes from the root
        // row's pointers and the entity, never from the name.
        {
            Upserter up(db_, "collection",
                        {"kind", "name", "position", "folder_location_id", "criteria", "criteria_format", "origin_entity",
                         "origin_created_at"},
                        {"created_at"});
            for (auto& co : cat.collections) {
                by_pk[co.pk] = &co;
                std::string kind = co.kind;
                if (co.pk == cat.root_collection) kind = "root";
                else if (co.pk == cat.recent_imports_collection) kind = "recent_imports";
                else if (co.pk == cat.recent_captures_collection) kind = "recent_captures";
                std::optional<int64_t> folder;
                if (co.folder_location) {
                    auto l = loc_id.find(*co.folder_location);
                    if (l != loc_id.end()) folder = l->second;
                }
                auto [id, st] = up.put(co.uuid, co.uuid,
                                       {v(kind), v(co.name), v(co.position), v(folder), v(co.smart_criteria),
                                        co.smart_criteria ? Val(std::string("capture_one")) : Val(), v(co.entity),
                                        v(co.created_at)},
                                       {Val(now)});
                tc.note(st);
                col_id[co.pk] = id;
                seen.insert(id);
            }
        }
        tc.removed = mark_removed(db_, "collection", seen);

        // Parents. A folder whose parent row is gone -- Capture One leaves
        // these behind when an intermediate folder is removed -- hangs from
        // its nearest ancestor folder by path, which is where Capture One
        // itself shows it.
        int64_t repaired = 0;
        build_location_cache();
        std::vector<std::pair<std::string, int64_t>> folder_dirs;  // resolved dir, collection pk
        for (auto& co : cat.collections) {
            if (co.kind == "folder" && co.folder_location && loc_id.count(*co.folder_location))
                folder_dirs.emplace_back(resolve_location(loc_id[*co.folder_location]), co.pk);
        }
        {
            auto setp = db_.prepare("UPDATE collection SET parent_id = ?1 WHERE id = ?2 AND parent_id IS NOT ?1");
            for (auto& co : cat.collections) {
                std::optional<int64_t> parent;
                if (co.parent && col_id.count(*co.parent)) {
                    parent = col_id[*co.parent];
                } else if (co.parent) {
                    if (co.kind == "folder" && co.folder_location && loc_id.count(*co.folder_location)) {
                        std::string mine = resolve_location(loc_id[*co.folder_location]);
                        size_t best = 0;
                        for (auto& [dir, pk] : folder_dirs) {
                            if (pk != co.pk && is_prefix_dir(dir, mine) && dir.size() >= best) {
                                best = dir.size();
                                parent = col_id[pk];
                            }
                        }
                    } else if (cat.root_collection && col_id.count(cat.root_collection)) {
                        parent = col_id[cat.root_collection];
                    }
                    ++repaired;
                }
                setp.bind(1, parent).bind(2, col_id[co.pk]);
                setp.run();
            }
        }
        Json cj = tc.to_json();
        cj["parents_repaired"] = repaired;
        report["collections"] = cj;

        // Album membership is Capture One's, so it is replaced whole.
        db_.exec("DELETE FROM collection_image WHERE origin = 'capture_one'");
        {
            auto ins = db_.prepare("INSERT OR IGNORE INTO collection_image(collection_id, image_id, position, origin)"
                                   " VALUES (?, ?, ?, 'capture_one')");
            int64_t n = 0;
            for (auto& [c, i] : cat.album_members) {
                auto ci = col_id.find(c);
                auto ii = img_id.find(i);
                if (ci == col_id.end() || ii == img_id.end()) continue;
                ins.bind(1, ci->second).bind(2, ii->second).bind(3, ++n);
                ins.run();
            }
            report["album_members"] = n;
        }

        Tally tk;
        seen.clear();
        {
            Upserter up(db_, "keyword", {"name"}, {});
            std::map<int64_t, int64_t> kw_id;
            for (auto& k : cat.keywords) {
                auto [id, st] = up.put(std::to_string(k.pk), new_uuid(), {v(k.name)});
                tk.note(st);
                kw_id[k.pk] = id;
                seen.insert(id);
            }
            auto setp = db_.prepare("UPDATE keyword SET parent_id = ? WHERE id = ?");
            for (auto& k : cat.keywords) {
                std::optional<int64_t> parent;
                if (k.parent && kw_id.count(*k.parent)) parent = kw_id[*k.parent];
                setp.bind(1, parent).bind(2, kw_id[k.pk]);
                setp.run();
            }
        }
        tk.removed = mark_removed(db_, "keyword", seen);
        report["keywords"] = tk.to_json();

        set_meta_value("origin_document_uuid", cat.document_uuid);
        set_meta_value("origin_format", cat.format);
        set_meta_value("origin_path", loc.package);
        set_meta_value("origin_database", loc.database);
        set_meta_value("origin_fingerprint", snap.source.to_json().dump());
        set_meta_value("origin_synced_at", std::to_string(now));
        if (meta("name").empty() || meta("name") == fs::path(path_).stem().string()) {
            // A linked library is named after the catalog it mirrors.
            set_meta_value("name", fs::path(loc.package).stem().string());
        }
        report["warnings"] = warnings;
        report["document_uuid"] = cat.document_uuid;
        report["format"] = cat.format;
        report["snapshot_attempts"] = snap.attempts;
        auto t_end = std::chrono::steady_clock::now();
        report["ms"] = {{"snapshot_and_read", std::chrono::duration<double, std::milli>(t_read - t0).count()},
                        {"write", std::chrono::duration<double, std::milli>(t_end - t_read).count()}};
        auto log = db_.prepare("INSERT INTO sync_log(at, report) VALUES (?, ?)");
        log.bind(1, now).bind(2, report.dump());
        log.run();
        t.commit();
    }
    locations_.reset();
    report["skipped"] = false;
    return report;
}

// --- reading ---------------------------------------------------------------------------------

/// The parts of an images query that become SQL. Shared by `images`, by
/// `images.facets` and by a SpektraLab smart album, which is a saved filter.
struct Where {
    std::string sql = "1";
    std::vector<Val> binds;
    void add(const std::string& clause) { sql += " AND (" + clause + ")"; }
    void add(const std::string& clause, Val b) { add(clause); binds.push_back(std::move(b)); }
};

namespace {

const char* kPrimary =
    "LEFT JOIN variant pv ON pv.id = (SELECT id FROM variant WHERE image_id = i.id AND origin_state = 'present'"
    " ORDER BY position LIMIT 1)";
const char* kRating = "COALESCE(pv.rating, pv.origin_rating, 0)";
const char* kColor = "NULLIF(COALESCE(pv.color_tag, pv.origin_color_tag, 0), 0)";
const char* kTrashed = "COALESCE(i.trashed, i.origin_trashed)";

/// The filter's variant keys (rating, colour tag, keywords) as one condition
/// on the variant `v` (0.4.0), "" if it has none. They are a variant's, so a
/// variant matches when it matches all of them: 4 stars, purple and
/// "portrait" is one variant that is all three, not one 4-star variant and
/// another purple one. Rating and colour are integers, written into the SQL;
/// the keywords are bound, appended to `binds` in the order of their `?`.
std::string variant_match(const Json& f, const std::string& v, std::vector<Val>& binds) {
    const std::string rating = "COALESCE(" + v + ".rating, " + v + ".origin_rating, 0)";
    const std::string color = "COALESCE(" + v + ".color_tag, " + v + ".origin_color_tag, 0)";
    std::string m;
    auto add = [&](const std::string& c) { m += (m.empty() ? "" : " AND ") + c; };
    auto in = [&](const char* key) {
        std::string s;
        for (auto& x : f[key]) s += (s.empty() ? "" : ",") + std::to_string(x.get<int64_t>());
        return "(" + s + ")";
    };
    auto listed = [&](const char* key) { return f.contains(key) && f[key].is_array() && !f[key].empty(); };
    if (f.value("rejected", false)) add(v + ".rejected = 1");
    if (f.contains("min_rating")) add(rating + " >= " + std::to_string(f["min_rating"].get<int64_t>()));
    if (f.contains("max_rating")) add(rating + " <= " + std::to_string(f["max_rating"].get<int64_t>()));
    if (listed("ratings")) add(rating + " IN " + in("ratings"));
    if (listed("color_tags")) add(color + " IN " + in("color_tags"));
    if (listed("keywords")) {
        std::string q;
        for (auto& k : f["keywords"]) {
            q += q.empty() ? "?" : ",?";
            binds.push_back(Val(k.get<std::string>()));
        }
        add("EXISTS (SELECT 1 FROM variant_keyword kw WHERE kw.variant_id = " + v + ".id AND kw.keyword IN (" + q + "))");
    }
    return m;
}

void apply_filter(Where& w, const Json& f) {
    if (!f.is_object()) return;
    // Rating, colour tag and keywords match an image when any of its present
    // variants matches (0.4.0; the primary alone before), so a variant is
    // found by its own stars and words. Still one row per image. An image with
    // no present variant is judged as before, by the primary's absent values
    // (0 stars, no tag, no keyword).
    if (std::string m = variant_match(f, "av", w.binds); !m.empty())
        w.add("EXISTS (SELECT 1 FROM variant av WHERE av.image_id = i.id AND av.origin_state = 'present' AND " + m +
              ") OR (pv.id IS NULL AND " + variant_match(f, "pv", w.binds) + ")");
    if (f.contains("kinds") && f["kinds"].is_array() && !f["kinds"].empty()) {
        std::string in;
        for (auto& k : f["kinds"]) {
            std::string s = k.get<std::string>();
            if (s.find('\'') != std::string::npos) throw ApiError("invalid_params", "bad kind");
            in += (in.empty() ? "'" : ",'") + s + "'";
        }
        w.add("i.kind IN (" + in + ")");
    }
    if (f.contains("text") && f["text"].is_string() && !f["text"].get<std::string>().empty()) {
        std::string like = "%" + f["text"].get<std::string>() + "%";
        w.add("i.file_name LIKE ? OR i.display_name LIKE ?");
        w.binds.push_back(Val(like));
        w.binds.push_back(Val(like));
    }
    if (f.contains("captured_from")) {
        auto t = parse_local(f["captured_from"].get<std::string>());
        if (!t) throw ApiError("invalid_params", "captured_from must be YYYY-MM-DD[THH:MM:SS]");
        w.add("i.captured_local >= ?", Val(*t));
    }
    if (f.contains("captured_to")) {
        auto t = parse_local(f["captured_to"].get<std::string>());
        if (!t) throw ApiError("invalid_params", "captured_to must be YYYY-MM-DD[THH:MM:SS]");
        w.add("i.captured_local < ?", Val(*t));
    }
    if (f.contains("camera_model") && f["camera_model"].is_string()) w.add("i.camera_model = ?", Val(f["camera_model"].get<std::string>()));
    // Any of several values, as a facet's ticks are. A null in the list is
    // "not known" (a file with no camera in its header).
    auto any_of = [&](const char* key, const std::string& column) {
        if (!f.contains(key) || !f[key].is_array() || f[key].empty()) return;
        std::string in, clause;
        bool null = false;
        for (auto& x : f[key]) {
            if (x.is_null()) { null = true; continue; }
            if (!x.is_string()) throw ApiError("invalid_params", std::string("'") + key + "' must hold strings or null");
            in += in.empty() ? "?" : ",?";
            w.binds.push_back(Val(x.get<std::string>()));
        }
        if (!in.empty()) clause = column + " IN (" + in + ")";
        if (null) clause += std::string(clause.empty() ? "" : " OR ") + column + " IS NULL";
        w.add(clause);
    };
    any_of("camera_models", "i.camera_model");
    any_of("lenses", "i.lens");
    if (f.contains("described") && f["described"].is_boolean())
        w.add(std::string("i.described_at IS ") + (f["described"].get<bool>() ? "NOT NULL" : "NULL"));
    if (f.contains("has_edit") && f["has_edit"].is_boolean())
        w.add(std::string(f["has_edit"].get<bool>() ? "" : "NOT ") +
              "EXISTS (SELECT 1 FROM edit e JOIN variant ev ON ev.id = e.variant_id WHERE ev.image_id = i.id)");
}

}  // namespace

int64_t Library::image_id(const std::string& uuid) {
    auto s = db_.prepare("SELECT id FROM image WHERE uuid = ?");
    s.bind(1, uuid);
    if (!s.step()) throw ApiError("not_found", "no image " + uuid);
    return s.i64(0);
}

int64_t Library::variant_id(const std::string& uuid) {
    auto s = db_.prepare("SELECT id FROM variant WHERE uuid = ?");
    s.bind(1, uuid);
    if (!s.step()) throw ApiError("not_found", "no variant " + uuid);
    return s.i64(0);
}

int64_t Library::collection_id(const std::string& uuid, std::string* kind, std::string* origin) {
    auto s = db_.prepare("SELECT id, kind, origin FROM collection WHERE uuid = ?");
    s.bind(1, uuid);
    if (!s.step()) throw ApiError("not_found", "no collection " + uuid);
    if (kind) *kind = s.text(1);
    if (origin) *origin = s.text(2);
    return s.i64(0);
}

Json Library::collections(const Json& params) {
    bool include_removed = params.is_object() && params.value("include_removed", false);
    struct Row {
        int64_t id;
        std::optional<int64_t> parent;
        std::string uuid, kind, name, origin, state;
        std::optional<int64_t> position, folder;
        std::optional<std::string> criteria, criteria_format, entity;
        double created_at;
    };
    std::vector<Row> rows;
    {
        auto s = db_.prepare("SELECT id, parent_id, uuid, kind, name, origin, origin_state, position, folder_location_id,"
                             " criteria, criteria_format, origin_entity, COALESCE(origin_created_at, created_at)"
                             " FROM collection ORDER BY parent_id, position, name");
        while (s.step()) {
            Row r{s.i64(0), s.opt_i64(1), s.text(2), s.text(3), s.text(4), s.text(5), s.text(6), s.opt_i64(7),
                  s.opt_i64(8), s.opt_text(9), s.opt_text(10), s.opt_text(11), s.f64(12)};
            if (!include_removed && r.state != "present") continue;
            rows.push_back(std::move(r));
        }
    }
    std::map<int64_t, std::vector<int64_t>> children;
    std::map<int64_t, const Row*> by_id;
    for (auto& r : rows) {
        by_id[r.id] = &r;
        if (r.parent) children[*r.parent].push_back(r.id);
    }
    std::map<int64_t, std::string> uuid_of;
    for (auto& r : rows) uuid_of[r.id] = r.uuid;

    auto count = [&](const std::string& where, const std::vector<Val>& binds) -> int64_t {
        auto s = db_.prepare(std::string("SELECT count(*) FROM image i ") + kPrimary + " WHERE i.origin_state = 'present' AND " + where);
        for (size_t k = 0; k < binds.size(); ++k) bind_val(s, int(k) + 1, binds[k]);
        s.step();
        return s.i64(0);
    };
    std::string visible = std::string(kTrashed) + " = 0";

    Json out = Json::array();
    for (auto& r : rows) {
        Json j;
        j["uuid"] = r.uuid;
        j["parent"] = r.parent && uuid_of.count(*r.parent) ? Json(uuid_of[*r.parent]) : Json(nullptr);
        j["kind"] = r.kind;
        j["name"] = r.name;
        j["position"] = opt(r.position);
        j["origin"] = r.origin;
        if (r.state != "present") j["origin_state"] = r.state;
        // SpektraLab's own albums, groups, projects and smart albums; never
        // Capture One's, a folder (where files are) or a fixed row.
        j["editable"] = r.origin == "local" &&
                        (r.kind == "album" || r.kind == "group" || r.kind == "project" || r.kind == "smart_album");
        j["created_at"] = iso(r.created_at, true);
        // What to call it: its name, or a folder's own name where Capture One
        // stores none (its folders are named by their path).
        std::string title = r.name;
        if (title.empty() && r.kind == "folder" && r.folder) {
            std::string dir = resolve_location(*r.folder);
            title = fs::path(dir).filename().string();
            if (title.empty()) title = dir;
        }
        j["title"] = title;
        Json count_j = nullptr;
        if (r.kind == "album" || r.kind == "variant_album") {
            count_j = count(visible + " AND i.id IN (SELECT image_id FROM collection_image WHERE collection_id = ?)", {Val(r.id)});
        } else if (r.kind == "folder" && r.folder) {
            j["folder"] = resolve_location(*r.folder);
            count_j = count(visible + " AND i.location_id = ?", {Val(*r.folder)});
        } else if (r.kind == "all_images") {
            count_j = count(visible, {});
        } else if (r.kind == "trash") {
            count_j = count(std::string(kTrashed) + " = 1", {});
        } else if (r.kind == "in_library") {
            count_j = count(visible + " AND i.inside_library = 1", {});
        } else if (r.kind == "smart_album") {
            if (r.criteria_format.value_or("") == "spklib" && r.criteria) {
                Where w;
                apply_filter(w, Json::parse(*r.criteria));
                count_j = count(visible + " AND " + w.sql, w.binds);
                j["criteria"] = Json::parse(*r.criteria);
            } else {
                j["supported"] = false;  // Capture One's criteria are stored, not evaluated (docs/DESIGN.md)
            }
        } else if (r.kind == "project" || r.kind == "group" || r.kind == "root" || r.kind == "recent_imports" ||
                   r.kind == "recent_captures") {
            // A container shows what its albums hold.
            std::vector<int64_t> stack{r.id}, albums;
            while (!stack.empty()) {
                int64_t c = stack.back();
                stack.pop_back();
                for (int64_t ch : children[c]) {
                    auto& k = by_id[ch]->kind;
                    if (k == "album" || k == "variant_album") albums.push_back(ch);
                    else if (k == "project" || k == "group" || k == "recent_imports" || k == "recent_captures") stack.push_back(ch);
                }
            }
            if (r.kind != "root") {
                std::string in;
                for (int64_t a : albums) in += (in.empty() ? "" : ",") + std::to_string(a);
                count_j = albums.empty() ? 0 : count(visible + " AND i.id IN (SELECT image_id FROM collection_image WHERE collection_id IN (" + in + "))", {});
            }
        }
        j["image_count"] = count_j;
        if (r.entity) j["capture_one_entity"] = *r.entity;
        out.push_back(std::move(j));
    }
    return {{"collections", out}};
}

void Library::scope(const Json& params, Where& w) {
    const Json p = params.is_object() ? params : Json::object();
    bool include_removed = p.value("include_removed", false);
    bool include_trashed = p.value("include_trashed", false);
    if (!include_removed) w.add("i.origin_state = 'present'");
    bool trashed_view = false;

    if (p.contains("collection") && !p["collection"].is_null()) {
        std::string kind;
        int64_t cid = collection_id(need_string(p, "collection"), &kind);
        auto s = db_.prepare("SELECT folder_location_id, criteria, criteria_format FROM collection WHERE id = ?");
        s.bind(1, cid);
        s.step();
        if (kind == "album" || kind == "variant_album") {
            w.add("i.id IN (SELECT image_id FROM collection_image WHERE collection_id = ?)", Val(cid));
        } else if (kind == "folder") {
            if (s.is_null(0)) throw ApiError("unsupported", "folder without a location");
            if (p.value("recursive", false)) {
                if (!locations_) build_location_cache();
                std::string mine = resolve_location(s.i64(0));
                std::string in = std::to_string(s.i64(0));
                for (auto& [id, dir] : locations_->dir)
                    if (is_prefix_dir(mine, dir)) in += "," + std::to_string(id);
                w.add("i.location_id IN (" + in + ")");
            } else {
                w.add("i.location_id = ?", Val(s.i64(0)));
            }
        } else if (kind == "trash") {
            trashed_view = true;
        } else if (kind == "in_library") {
            w.add("i.inside_library = 1");
        } else if (kind == "all_images" || kind == "root") {
        } else if (kind == "smart_album") {
            if (s.opt_text(2).value_or("") != "spklib") throw ApiError("unsupported", "Capture One smart album criteria are not evaluated");
            apply_filter(w, Json::parse(s.text(1)));
        } else if (kind == "project" || kind == "group" || kind == "recent_imports" || kind == "recent_captures") {
            w.add("i.id IN (WITH RECURSIVE sub(id) AS (SELECT ? UNION SELECT c.id FROM collection c JOIN sub ON c.parent_id = sub.id)"
                  " SELECT image_id FROM collection_image WHERE collection_id IN (SELECT id FROM sub))",
                  Val(cid));
        } else {
            throw ApiError("unsupported", "cannot list a collection of kind " + kind);
        }
    }
    if (p.contains("images")) {
        auto uuids = string_list(p, "images");
        std::string in;
        for (size_t k = 0; k < uuids.size(); ++k) in += k ? ",?" : "?";
        w.add(uuids.empty() ? "0" : "i.uuid IN (" + in + ")");
        for (auto& u : uuids) w.binds.push_back(Val(u));
    }
    if (trashed_view) w.add(std::string(kTrashed) + " = 1");
    else if (!include_trashed) w.add(std::string(kTrashed) + " = 0");
    if (p.contains("filter")) {
        if (p["filter"].value("rejected", false) && meta("schema_version") != "4")
            throw ApiError("unsupported", "rejection filtering needs schema 4");
        apply_filter(w, p["filter"]);
    }
}

Json Library::images(const Json& params) {
    const Json p = params.is_object() ? params : Json::object();
    Where w;
    scope(p, w);
    bool include_removed = p.value("include_removed", false);

    std::string sort = p.value("sort", std::string("captured"));
    std::string order = sort == "captured" ? "i.captured_local IS NULL, i.captured_local, i.file_name"
                      : sort == "imported" ? "i.imported_at, i.file_name"
                      : sort == "name"     ? "i.file_name COLLATE NOCASE, i.id"
                      : sort == "rating"   ? std::string(kRating) + " DESC, i.captured_local, i.file_name"
                      : sort == "added"    ? "i.added_at, i.id"
                                           : "";
    if (order.empty()) throw ApiError("invalid_params", "sort must be captured, imported, name, rating or added");
    if (p.value("descending", false)) {
        // Reverse every key; NULL-last for capture time stays NULL-last.
        if (sort == "captured") order = "i.captured_local IS NULL, i.captured_local DESC, i.file_name DESC";
        else if (sort == "imported") order = "i.imported_at DESC, i.file_name DESC";
        else if (sort == "name") order = "i.file_name COLLATE NOCASE DESC, i.id DESC";
        else if (sort == "rating") order = std::string(kRating) + " ASC, i.captured_local DESC";
        else order = "i.added_at DESC, i.id DESC";
    }
    int64_t offset = p.value("offset", int64_t{0});
    int64_t limit = p.value("limit", int64_t{-1});

    int64_t total;
    {
        auto s = db_.prepare(std::string("SELECT count(*) FROM image i ") + kPrimary + " WHERE " + w.sql);
        for (size_t k = 0; k < w.binds.size(); ++k) bind_val(s, int(k) + 1, w.binds[k]);
        s.step();
        total = s.i64(0);
    }

    const bool adjustments = meta("schema_version") == "4";
    std::string sql = std::string(
        "SELECT i.id, i.uuid, i.location_id, i.file_name, i.display_name, i.kind, i.inside_library, i.width, i.height,"
        " i.file_size, i.captured_local, i.imported_at, i.camera_make, i.camera_model, i.lens, i.iso, i.aperture,"
        " i.shutter, i.focal_length, i.exposure_comp, ") + kTrashed + ", i.origin, i.origin_state, " + kRating + ", " +
        kColor + ", i.gps_lat, i.gps_lon, i.gps_alt, i.described_at, i.added_at, " + (adjustments ? "i.clock_offset" : "0") + " FROM image i " + kPrimary + " WHERE " + w.sql + " ORDER BY " + order +
        " LIMIT ? OFFSET ?";
    auto s = db_.prepare(sql);
    size_t k = 0;
    for (; k < w.binds.size(); ++k) bind_val(s, int(k) + 1, w.binds[k]);
    s.bind(int(k) + 1, limit).bind(int(k) + 2, offset);

    bool check = p.value("check_files", false);
    bool full = p.value("full", false);
    if (!locations_) build_location_cache();
    Json list = Json::array();
    std::vector<int64_t> ids;
    std::map<int64_t, size_t> index_of;
    while (s.step()) {
        Json j;
        j["uuid"] = s.text(1);
        std::string dir = resolve_location(s.i64(2));
        j["path"] = join_path(dir, s.text(3));
        j["file_name"] = s.text(3);
        j["kind"] = s.text(5);
        j["rating"] = s.i64(23);
        j["color_tag"] = opt(s.opt_i64(24));
        j["trashed"] = s.i64(20) != 0;
        j["captured_local"] = s.is_null(10) ? Json(nullptr) : Json(iso(s.f64(10), false));
        if (full) {
            j["display_name"] = s.text(4);
            j["inside_library"] = s.i64(6) != 0;
            j["width"] = opt(s.opt_i64(7));
            j["height"] = opt(s.opt_i64(8));
            j["file_size"] = opt(s.opt_i64(9));
            j["imported_at"] = s.is_null(11) ? Json(nullptr) : Json(iso(s.f64(11), true));
            j["camera"] = {{"make", opt(s.opt_text(12))}, {"model", opt(s.opt_text(13))}, {"lens", opt(s.opt_text(14))}};
            j["exposure"] = {{"iso", opt(s.opt_i64(15))}, {"aperture", opt(s.opt_f64(16))}, {"shutter", opt(s.opt_f64(17))},
                             {"focal_length", opt(s.opt_f64(18))}, {"compensation", opt(s.opt_text(19))}};
            j["gps"] = {{"lat", opt(s.opt_text(25))}, {"lon", opt(s.opt_text(26))}, {"alt", opt(s.opt_text(27))}};
            j["described"] = !s.is_null(28);
            j["added_at"] = iso(s.f64(29), true);
            j["clock_offset"] = s.i64(30);
        }
        j["origin"] = s.text(21);
        if (s.text(22) != "present") j["origin_state"] = s.text(22);
        if (check) {
            struct stat st {};
            j["exists"] = ::stat(j["path"].get<std::string>().c_str(), &st) == 0;
        }
        ids.push_back(s.i64(0));
        index_of[s.i64(0)] = list.size();
        list.push_back(std::move(j));
    }
    // Variants for the page, in one statement.
    if (!ids.empty()) {
        std::string in;
        for (auto id : ids) in += (in.empty() ? "" : ",") + std::to_string(id);
        auto vs = db_.prepare("SELECT v.image_id, v.uuid, v.position, COALESCE(v.rating, v.origin_rating, 0),"
                              " NULLIF(COALESCE(v.color_tag, v.origin_color_tag, 0), 0), e.revision, v.origin,"
                              " v.origin_state, " + std::string(adjustments ? "v.rejected" : "0") +
                              " FROM variant v LEFT JOIN edit e ON e.variant_id = v.id WHERE v.image_id IN (" +
                              in + ") ORDER BY v.image_id, v.position");
        while (vs.step()) {
            if (!include_removed && vs.text(7) != "present") continue;
            Json vj{{"uuid", vs.text(1)}, {"position", vs.i64(2)}, {"rating", vs.i64(3)}, {"color_tag", opt(vs.opt_i64(4))},
                    {"edit_revision", opt(vs.opt_i64(5))}, {"origin", vs.text(6)}};
            vj["rejected"] = vs.i64(8) != 0;
            list[index_of[vs.i64(0)]]["variants"].push_back(std::move(vj));
        }
    }
    return {{"total", total}, {"offset", offset}, {"images", list}};
}

Json Library::image(const Json& params) {
    int64_t id = image_id(need_string(params, "image"));
    const std::string uuid = params["image"].get<std::string>();
    // One image through the list path, so the two can never disagree.
    Json listed = images({{"include_removed", true}, {"include_trashed", true}, {"full", true}, {"check_files", true},
                          {"images", Json::array({uuid})}});
    Json one = listed["images"].at(0);
    // Per-variant detail: what Capture One says, what SpektraLab overrides.
    auto vs = db_.prepare("SELECT v.uuid, v.position, v.origin_rating, v.origin_color_tag, v.rating, v.color_tag,"
                          " v.origin_meta, v.origin_geometry, v.origin_modified, e.revision, e.modified_at, v.origin,"
                          " v.origin_state, " + std::string(meta("schema_version") == "4" ? "v.rejected" : "0") +
                          " FROM variant v LEFT JOIN edit e ON e.variant_id = v.id WHERE v.image_id = ? ORDER BY v.position");
    vs.bind(1, id);
    Json variants = Json::array();
    // A copied variant: what Capture One said at the copy or the last update.
    auto copied = db_.prepare("SELECT base FROM copy_source WHERE tbl = 'variant' AND row_uuid = ?");
    while (vs.step()) {
        Json vj;
        vj["uuid"] = vs.text(0);
        vj["position"] = vs.i64(1);
        vj["rating"] = vs.opt_i64(4) ? vs.i64(4) : vs.opt_i64(2).value_or(0);
        auto ct = vs.opt_i64(5) ? vs.opt_i64(5) : vs.opt_i64(3);
        vj["color_tag"] = ct && *ct != 0 ? Json(*ct) : Json(nullptr);
        vj["local"] = {{"rating", opt(vs.opt_i64(4))}, {"color_tag", opt(vs.opt_i64(5))}};
        vj["origin"] = vs.text(11);
        vj["rejected"] = vs.i64(13) != 0;
        if (vs.text(11) == kOriginC1) {
            vj["capture_one"] = {{"rating", opt(vs.opt_i64(2))}, {"color_tag", opt(vs.opt_i64(3))},
                                 {"metadata", vs.is_null(6) ? Json::object() : Json::parse(vs.text(6))},
                                 {"geometry", vs.is_null(7) ? Json::object() : Json::parse(vs.text(7))},
                                 {"adjusted", vs.opt_i64(8).value_or(0) != 0}};
        } else {
            copied.bind(1, vs.text(0));
            if (copied.step()) {
                Json base = Json::parse(copied.text(0));
                vj["capture_one"] = {{"rating", base.value("rating", Json(nullptr))},
                                     {"color_tag", base.value("color_tag", Json(nullptr))},
                                     {"metadata", vs.is_null(6) ? Json::object() : Json::parse(vs.text(6))},
                                     {"geometry", vs.is_null(7) ? Json::object() : Json::parse(vs.text(7))},
                                     {"adjusted", vs.opt_i64(8).value_or(0) != 0}};
            }
            copied.reset();
        }
        vj["edit_revision"] = opt(vs.opt_i64(9));
        if (!vs.is_null(10)) vj["edit_modified_at"] = iso(vs.f64(10), true);
        if (vs.text(12) != "present") vj["origin_state"] = vs.text(12);
        variants.push_back(std::move(vj));
    }
    one["variants"] = variants;
    Json albums = Json::array();
    auto as = db_.prepare("SELECT c.uuid, c.name, c.origin FROM collection_image ci JOIN collection c ON c.id = ci.collection_id"
                          " WHERE ci.image_id = ? AND c.origin_state = 'present' ORDER BY c.name");
    as.bind(1, id);
    while (as.step()) albums.push_back({{"uuid", as.text(0)}, {"name", as.text(1)}, {"origin", as.text(2)}});
    one["albums"] = albums;
    return one;
}

Json Library::lookup(const Json& params) {
    if (!locations_) build_location_cache();
    auto s = db_.prepare("SELECT i.uuid, i.origin_state, (SELECT uuid FROM variant WHERE image_id = i.id AND origin_state = 'present'"
                         " ORDER BY position LIMIT 1) FROM image i WHERE i.location_id = ? AND i.file_name = ?");
    auto by_name = db_.prepare("SELECT i.uuid, i.origin_state, (SELECT uuid FROM variant WHERE image_id = i.id AND origin_state = 'present'"
                               " ORDER BY position LIMIT 1), i.file_name FROM image i WHERE i.location_id = ?");
    Json out = Json::array();
    for (auto& path : string_list(params, "paths")) {
        fs::path p = fs::path(path).lexically_normal();
        std::string dir = nfc(p.parent_path().string()), name = p.filename().string();
        Json hit = nullptr;
        auto it = locations_->by_dir.find(dir);
        if (it != locations_->by_dir.end()) {
            for (int64_t loc : it->second) {
                s.bind(1, loc).bind(2, name);
                if (s.step()) {
                    hit = {{"image", s.text(0)}, {"variant", opt(s.opt_text(2))}, {"origin_state", s.text(1)}};
                }
                s.reset();
                if (!hit.is_null()) break;
                // The same name in another normalisation form.
                std::string want = nfc(name);
                by_name.bind(1, loc);
                while (by_name.step()) {
                    if (nfc(by_name.text(3)) == want) {
                        hit = {{"image", by_name.text(0)}, {"variant", opt(by_name.opt_text(2))}, {"origin_state", by_name.text(1)}};
                        break;
                    }
                }
                by_name.reset();
                if (!hit.is_null()) break;
            }
        }
        out.push_back({{"path", path}, {"found", !hit.is_null()}, {"match", hit}});
    }
    return {{"results", out}};
}

Json Library::locations(const Json&) {
    if (!locations_) build_location_cache();
    Json out = Json::array();
    auto s = db_.prepare("SELECT l.id, l.uuid, l.base, l.root, l.path, l.volume, l.relinked_dir, l.origin, l.origin_state,"
                         " (SELECT count(*) FROM image i WHERE i.location_id = l.id AND i.origin_state = 'present')"
                         " FROM path_location l ORDER BY l.id");
    while (s.step()) {
        std::string dir = resolve_location(s.i64(0));
        std::error_code ec;
        Json j{{"uuid", s.text(1)}, {"base", s.text(2)}, {"path", dir}, {"volume", opt(s.opt_text(5))},
               {"relinked", !s.is_null(6)}, {"origin", s.text(7)}, {"image_count", s.i64(9)},
               {"online", fs::is_directory(dir, ec)}};
        if (s.text(8) != "present") j["origin_state"] = s.text(8);
        out.push_back(std::move(j));
    }
    return {{"locations", out}};
}

// --- writes SpektraLab owns ------------------------------------------------------------------

Json Library::edit_get(const Json& params) {
    int64_t vid = variant_id(need_string(params, "variant"));
    auto s = db_.prepare("SELECT json, revision, modified_at FROM edit WHERE variant_id = ?");
    s.bind(1, vid);
    if (!s.step()) return {{"variant", params["variant"]}, {"revision", 0}, {"edit", nullptr}};
    return {{"variant", params["variant"]}, {"revision", s.i64(1)}, {"modified_at", iso(s.f64(2), true)},
            {"edit", Json::parse(s.text(0))}};
}

Json Library::edit_put(const Json& params) {
    int64_t vid = variant_id(need_string(params, "variant"));
    if (!params.contains("edit") || !params["edit"].is_object()) throw ApiError("invalid_params", "'edit' must be a JSON object");
    if (!params.contains("base_revision") || !params["base_revision"].is_number_integer())
        throw ApiError("invalid_params", "'base_revision' is required: the revision this edit was made on (0 for none)");
    int64_t base = params["base_revision"].get<int64_t>();
    Transaction t(db_);
    int64_t current = 0;
    {
        auto s = db_.prepare("SELECT revision FROM edit WHERE variant_id = ?");
        s.bind(1, vid);
        if (s.step()) current = s.i64(0);
    }
    if (base != current)
        throw ApiError("conflict", "the edit is at revision " + std::to_string(current) + ", not " + std::to_string(base),
                       {{"revision", current}});
    // nlohmann's dump of the parsed object -- the text the app sent, minus
    // whitespace. Key order is the app's.
    std::string text = params["edit"].dump();
    auto s = db_.prepare("INSERT INTO edit(variant_id, json, revision, modified_at) VALUES (?1, ?2, ?3, ?4)"
                         " ON CONFLICT(variant_id) DO UPDATE SET json = ?2, revision = ?3, modified_at = ?4");
    double now = now_unix();
    s.bind(1, vid).bind(2, text).bind(3, current + 1).bind(4, now);
    s.run();
    t.commit();
    return {{"variant", params["variant"]}, {"revision", current + 1}, {"modified_at", iso(now, true)}};
}

Json Library::edit_delete(const Json& params) {
    int64_t vid = variant_id(need_string(params, "variant"));
    auto s = db_.prepare("DELETE FROM edit WHERE variant_id = ?");
    s.bind(1, vid);
    s.run();
    return {{"variant", params["variant"]}, {"deleted", db_.changes() > 0}};
}

Json Library::set_meta(const Json& params) {
    std::vector<int64_t> targets;
    for (auto& u : string_list(params, "variants")) targets.push_back(variant_id(u));
    for (auto& u : string_list(params, "images")) {
        int64_t iid = image_id(u);
        auto s = db_.prepare("SELECT id FROM variant WHERE image_id = ? AND origin_state = 'present' ORDER BY position LIMIT 1");
        s.bind(1, iid);
        if (!s.step()) throw ApiError("not_found", "image " + u + " has no variant");
        targets.push_back(s.i64(0));
    }
    if (targets.empty()) throw ApiError("invalid_params", "give 'variants' or 'images'");
    bool has_rating = params.contains("rating"), has_color = params.contains("color_tag");
    if (!has_rating && !has_color) throw ApiError("invalid_params", "give 'rating' and/or 'color_tag' (null clears SpektraLab's value)");
    auto check = [&](const char* key, int lo, int hi) -> std::optional<int64_t> {
        const Json& x = params[key];
        if (x.is_null()) return std::nullopt;
        if (!x.is_number_integer() || x.get<int64_t>() < lo || x.get<int64_t>() > hi)
            throw ApiError("invalid_params", std::string(key) + " must be " + std::to_string(lo) + "..." + std::to_string(hi) + " or null");
        return x.get<int64_t>();
    };
    std::optional<int64_t> rating, color;
    if (has_rating) rating = check("rating", 0, 5);
    if (has_color) color = check("color_tag", 0, 7);
    Transaction t(db_);
    auto up_r = db_.prepare("UPDATE variant SET rating = ? WHERE id = ?");
    auto up_c = db_.prepare("UPDATE variant SET color_tag = ? WHERE id = ?");
    for (int64_t id : targets) {
        if (has_rating) { up_r.bind(1, rating).bind(2, id); up_r.run(); }
        if (has_color) { up_c.bind(1, color).bind(2, id); up_c.run(); }
    }
    t.commit();
    return {{"updated", targets.size()}};
}

// One transaction per user action. A stale undo or a vanished variant rolls
// back every preceding update. No operation here opens the photograph.
Json Library::adjust(const Json& params) {
    require_own_library();
    if (meta("schema_version") != "4") throw ApiError("unsupported", "upgrade before adjusting this library");
    const std::string kind = need_string(params, "kind");
    const bool reject = kind == "reject";
    if ((!reject && kind != "clock") || !params.contains("changes") ||
        !params["changes"].is_array() || params["changes"].empty())
        throw ApiError("invalid_params", "give kind reject or clock and changes");
    Transaction transaction(db_);
    auto update = db_.prepare(reject ?
        "UPDATE variant SET rejected=? WHERE uuid=? AND rejected=? AND origin='local' AND origin_state='present'"
        " AND EXISTS (SELECT 1 FROM image WHERE image.id=variant.image_id AND origin='local' AND origin_state='present' AND COALESCE(trashed,origin_trashed)=0)" :
        "UPDATE image SET captured_local=captured_local+?4, clock_offset=?1 WHERE uuid=?2 AND clock_offset=?3 AND origin='local'"
        " AND origin_state='present' AND captured_local IS NOT NULL AND COALESCE(trashed,origin_trashed)=0");
    std::set<std::string> seen;
    for (const auto& change : params["changes"]) {
        std::string id = need_string(change, "id");
        if (!seen.insert(id).second) throw ApiError("invalid_params", "duplicate adjustment target");
        auto value = [&](const char* key) {
            if (!change.contains(key) || !change[key].is_number_integer() ||
                change[key] < (reject ? 0 : INT32_MIN) || change[key] > (reject ? 1 : INT32_MAX))
                throw ApiError("invalid_params", "invalid adjustment value");
            return change[key].get<int64_t>();
        };
        int64_t from = value("from"), to = value("to");
        update.bind(1, to).bind(2, id).bind(3, from);
        if (!reject) update.bind(4, to - from);
        update.run();
        if (db_.changes() != 1) throw ApiError("conflict", "the selection or metadata changed");
    }
    transaction.commit();
    return {{"updated", seen.size()}, {"files_moved", false}};
}

Json Library::set_trashed(const Json& params) {
    require_own_library();
    auto uuids = string_list(params, "images");
    if (uuids.empty()) throw ApiError("invalid_params", "give 'images'");
    if (!params.contains("trashed") || !(params["trashed"].is_boolean() || params["trashed"].is_null()))
        throw ApiError("invalid_params", "'trashed' must be true, false or null (null follows Capture One)");
    Transaction t(db_);
    bool snapshot = params["trashed"] == true;
    if (snapshot) {
        db_.exec(kIdentityCache);
        locations_.reset();
    }
    ScanIdentity scan_identity;
    auto s = db_.prepare("UPDATE image SET trashed = ? WHERE id = ?");
    for (auto& u : uuids) {
        int64_t id = image_id(u);
        if (snapshot) {
            auto q = db_.prepare("SELECT location_id, file_name FROM image WHERE id=? AND COALESCE(trashed,origin_trashed)=0");
            q.bind(1, id);
            if (q.step()) {
                const auto name = q.text(1);
                auto key = scan_identity(join_path(resolve_location(q.i64(0)), name));
                if (!key.empty()) {
                    // The app rewrites its own recipe files by atomic replacement
                    // on edit. Snapshot those on first flag only. For photographs
                    // the identity recorded at import remains authoritative.
                    const auto ext = lower_ext(name);
                    auto save = db_.prepare(ext == "spektrapair" || ext == "spektradouble"
                        ? "INSERT OR REPLACE INTO image_identity VALUES (?, ?)"
                        : "INSERT OR IGNORE INTO image_identity VALUES (?, ?)");
                    save.bind(1, id).bind(2, key);
                    save.run();
                }
            }
        }
        if (params["trashed"].is_null()) s.bind(1, nullptr);
        else s.bind(1, int64_t(params["trashed"].get<bool>()));
        s.bind(2, id);
        s.run();
    }
    t.commit();
    return {{"updated", uuids.size()}, {"files_moved", false}};
}

bool trash_file(const std::string& path, std::string& destination);

namespace {
// Shared by the two record-only methods and the separate, confirmed file move.
// No client can pass a file path to these SQL operations.
void collect_imports(Db& db, int64_t id, std::set<int64_t>& batches) {
    auto batch = db.prepare("SELECT c.id FROM collection_image ci JOIN collection c ON ci.collection_id=c.id"
                            " JOIN collection p ON c.parent_id=p.id WHERE ci.image_id=? AND c.kind='album'"
                            " AND c.origin='local' AND p.kind='recent_imports' AND p.origin='local'");
    batch.bind(1, id);
    while (batch.step()) batches.insert(batch.i64(0));
}

void erase_image(Db& db, int64_t id) {
    for (const char* sql : {"DELETE FROM edit WHERE variant_id IN (SELECT id FROM variant WHERE image_id = ?)",
                            "DELETE FROM variant_keyword WHERE variant_id IN (SELECT id FROM variant WHERE image_id = ?)",
                            "DELETE FROM variant WHERE image_id = ?", "DELETE FROM collection_image WHERE image_id = ?",
                            "DELETE FROM fs_intent WHERE image_id = ?", "DELETE FROM image WHERE id = ?"}) {
        auto d = db.prepare(sql);
        d.bind(1, id);
        d.run();
    }
    if (db.changes() != 1) throw ApiError("conflict", "the image changed");
}

void prune_imports(Db& db, const std::set<int64_t>& batches) {
    for (auto id : batches) {
        auto d = db.prepare("DELETE FROM collection WHERE id=? AND NOT EXISTS"
                            " (SELECT 1 FROM collection_image WHERE collection_id=collection.id)"
                            " AND NOT EXISTS (SELECT 1 FROM collection c WHERE c.parent_id=collection.id)");
        d.bind(1, id);
        d.run();
    }
}

// Treat files in a Capture One package or session as protected even if they
// entered the library through a folder reference. Never trash something
// already inside the system Trash, a directory, a sidecar or a symlink.
bool protected_parent(fs::path dir, std::map<fs::path, bool>& known) {
    if (dir.empty() || dir == dir.root_path()) return false;
    if (auto it = known.find(dir); it != known.end()) return it->second;
    auto leaf = dir.filename().string();
    auto ext = lower_ext(leaf);
    bool held = ext == "cocatalog" || (leaf.starts_with('.') && (ext == "trash" || ext == "trashes"));
    // Do not require permission to enumerate every ancestor of a user-selected file.
    std::error_code ec;
    if (!held) {
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            auto ext = lower_ext(it->path().filename().string());
            if (ext == "cosessiondb" || ext == "cocatalogdb") { held = true; break; }
        }
    }
    return known[dir] = held || protected_parent(dir.parent_path(), known);
}

// Keep the candidate open across the system call, without reading a single
// pixel. F_GETPATH can verify a move even if we can't list the user's Trash.
struct OpenPhoto {
    explicit OpenPhoto(const std::string& path)
        : fd(::open(path.c_str(), O_EVTONLY | O_NOFOLLOW | O_CLOEXEC)) {}
    OpenPhoto(const OpenPhoto&) = delete;
    OpenPhoto& operator=(const OpenPhoto&) = delete;
    ~OpenPhoto() { if (fd >= 0) ::close(fd); }
    int fd;
};
}  // namespace

Json Library::move_to_system_trash(const Json& params) {
    require_own_library();
    if (meta("schema_version") != "4")
        throw ApiError("unsupported", "upgrade the library before deleting photos");
    if (!params.contains("items") || !params["items"].is_array() || params["items"].empty())
        throw ApiError("invalid_params", "give the confirmed image IDs and paths");
    // Validate the entire request before the first move. Only database paths
    // are passed to Foundation. A caller's path is a precondition, never a target.
    std::map<std::string, std::string> items;
    for (auto& item : params["items"]) {
        auto id = need_string(item, "image"), path = need_string(item, "path");
        auto [it, inserted] = items.emplace(id, path);
        if ((!inserted && it->second != path) || path.find('\0') != std::string::npos || !fs::path(path).is_absolute())
            throw ApiError("invalid_params", "expected one absolute path per image");
    }

    Json refused = Json::array();
    int64_t removed = 0;
    bool check_trash = false;
    std::map<fs::path, bool> protected_dirs;
    locations_.reset();
    // Each transaction holds the library's writer lock through exactly one
    // move. A Put Back, relink or edit may not slip between check and commit.
    for (auto& [uuid, expected] : items) {
        auto refuse = [&](const char* code) { refused.push_back({{"image", uuid}, {"code", code}}); };
        Transaction t(db_);
        auto q = db_.prepare("SELECT i.id, i.origin, i.origin_state, COALESCE(i.trashed,i.origin_trashed),"
                             " i.location_id, i.file_name, f.identity, EXISTS(SELECT 1 FROM copy_source c"
                             " WHERE c.tbl='image' AND c.row_uuid=i.uuid), p.base, p.root, p.path, p.relinked_dir"
                             " FROM image i JOIN path_location p ON p.id=i.location_id LEFT JOIN image_identity f"
                             " ON f.image_id=i.id WHERE i.uuid=?");
        q.bind(1, uuid);
        if (!q.step()) { refuse("not_found"); continue; }
        if (q.text(1) != "local" || q.i64(7) || q.text(8) == "origin") { refuse("read_only"); continue; }
        if (!q.i64(3)) { refuse("not_trashed"); continue; }
        const auto id = q.i64(0);
        // Another process may relink a folder between two per-photo commits.
        // Read this row under the writer lock, even when the cache is warm.
        const auto name = q.text(5), dir = location_dir(q, 8, path_, {}), path = join_path(dir, name);
        if (q.text(2) != "present" || dir.empty() || path != expected || name != fs::path(name).filename()
            || fs::path(path).lexically_normal() != path
            || (kind_for_extension(name) == "other" && lower_ext(name) != "spektradouble")) {
            refuse("changed"); continue;
        }
        const auto identity = q.text(6);
        if (identity.empty()) { refuse("identity_unavailable"); continue; }
        struct stat st {};
        if (::lstat(path.c_str(), &st) || !S_ISREG(st.st_mode)) { refuse("unavailable"); continue; }
        std::error_code ec;
        const auto canonical = fs::canonical(dir, ec);
        if (ec || protected_parent(canonical, protected_dirs)) { refuse("read_only"); continue; }
        std::set<int64_t> batches;
        collect_imports(db_, id, batches);
        ScanIdentity identify;
        OpenPhoto photo(path);
        if (photo.fd < 0 || ::fstat(photo.fd, &st)) { refuse("unavailable"); continue; }
        if (identify.key(path, st) != identity) { refuse("changed"); continue; }
        std::string moved;
        if (!trash_file(path, moved)) { refuse("trash_failed"); continue; }
        auto uncertain = [&] { check_trash = true; refuse("check_trash"); };
        // Never overwrite a replacement, even while recovering a failed
        // database commit. A file that cannot be restored stays in Trash.
        auto restore = [&] {
            return ::renamex_np(moved.c_str(), path.c_str(), RENAME_EXCL) == 0;
        };
        if (moved.empty() || ::lstat(path.c_str(), &st) == 0 || errno != ENOENT) {
            uncertain(); continue;
        }
        // A replacement racing the system move must never drop the record.
        const auto after = identify(moved);
        if (!after.empty() && after != identity) {
            if (restore()) refuse("changed"); else uncertain();
            continue;
        }
        if (after.empty()) {
            char actual[MAXPATHLEN]{};
            if (::fcntl(photo.fd, F_GETPATH, actual) || nfc(actual) != nfc(moved)) { uncertain(); continue; }
        }
        try {
            erase_image(db_, id);
            prune_imports(db_, batches);
            t.commit();
            ++removed;
        } catch (...) {
            if (restore()) refuse("record_failed"); else uncertain();
        }
    }
    return {{"removed", removed}, {"refused", refused}, {"files_moved", removed > 0 || check_trash}};
}

/// Forget images whose file is gone (0.3.1): the rows, their variants, edits,
/// keywords and album places. Never a file, and never a row whose file is
/// still there (`file_present`) or one of Capture One's (`read_only`): what the
/// app removes this way is a file of its own it has just deleted (a half-frame
/// pair's), never a photograph.
Json Library::remove_images(const Json& params, bool trash_only) {
    auto uuids = string_list(params, "images");
    if (uuids.empty()) throw ApiError("invalid_params", "give 'images'");
    int64_t removed = 0;
    Json refused = Json::array();
    Transaction t(db_);
    const bool mirror = meta("origin_kind", "none") != "none";
    if (trash_only && !mirror && meta("schema_version") != "4")
        throw ApiError("unsupported", "upgrade this library before forgetting records");
    std::set<std::string> seen;
    std::set<int64_t> batches;
    std::vector<std::pair<std::string, bool>> watched;
    if (trash_only && !mirror) {
        if (kind_ == "session") watched.emplace_back(path_, true);
        auto q = db_.prepare("SELECT location_id, recursive FROM watched_folder");
        while (q.step()) watched.emplace_back(resolve_location(q.i64(0)), q.i64(1) != 0);
    }
    for (auto& u : uuids) {
        if (trash_only && !seen.insert(u).second) continue;
        auto s = db_.prepare("SELECT id, origin, location_id, file_name, COALESCE(trashed, origin_trashed) FROM image WHERE uuid = ?");
        s.bind(1, u);
        if (!s.step()) { refused.push_back({{"image", u}, {"code", "not_found"}}); continue; }
        int64_t id = s.i64(0);
        if (s.text(1) != "local" || (trash_only && mirror)) { refused.push_back({{"image", u}, {"code", "read_only"}}); continue; }
        if (trash_only) {
            if (!s.i64(4)) { refused.push_back({{"image", u}, {"code", "not_trashed"}}); continue; }
            // An old offline row has no trustworthy identity. Refuse just that
            // watched record rather than letting its next scan resurrect it.
            if (!watched.empty()) {
                auto q = db_.prepare("SELECT 1 FROM image_identity WHERE image_id=?");
                q.bind(1, id);
                if (!q.step()) {
                    auto dir = resolve_location(s.i64(2));
                    bool scanned = false;
                    for (auto& [root, recursive] : watched)
                        if (root == dir || (recursive && is_prefix_dir(root, dir))) { scanned = true; break; }
                    if (scanned) { refused.push_back({{"image", u}, {"code", "identity_unavailable"}}); continue; }
                }
            }
            auto save = db_.prepare("INSERT OR IGNORE INTO scan_exclusion SELECT identity FROM image_identity WHERE image_id=?");
            save.bind(1, id);
            save.run();
            collect_imports(db_, id, batches);
        } else {
            std::error_code ec;
            if (fs::exists(join_path(resolve_location(s.i64(2)), s.text(3)), ec)) {
                refused.push_back({{"image", u}, {"code", "file_present"}});
                continue;
            }
        }
        erase_image(db_, id);
        ++removed;
    }
    prune_imports(db_, batches);
    t.commit();
    return {{"removed", removed}, {"refused", refused}, {"files_moved", false}};
}

Json Library::variant_create(const Json& params) {
    int64_t iid = image_id(need_string(params, "image"));
    Transaction t(db_);
    int64_t pos;
    {
        auto s = db_.prepare("SELECT COALESCE(MAX(position), 0) + 1 FROM variant WHERE image_id = ?");
        s.bind(1, iid);
        s.step();
        pos = s.i64(0);
    }
    std::string uuid = new_uuid();
    auto ins = db_.prepare("INSERT INTO variant(uuid, image_id, position, created_at) VALUES (?, ?, ?, ?)");
    ins.bind(1, uuid).bind(2, iid).bind(3, pos).bind(4, now_unix());
    ins.run();
    int64_t vid = db_.last_insert_id();
    bool copied = false;
    if (params.contains("from_variant") && params["from_variant"].is_string()) {
        int64_t from = variant_id(params["from_variant"].get<std::string>());
        auto cp = db_.prepare("INSERT INTO edit(variant_id, json, revision, modified_at) SELECT ?, json, 1, ? FROM edit WHERE variant_id = ?");
        cp.bind(1, vid).bind(2, now_unix()).bind(3, from);
        cp.run();
        copied = db_.changes() > 0;
    }
    t.commit();
    return {{"variant", uuid}, {"position", pos}, {"edit_copied", copied}};
}

/// Delete one variant (0.4.0): its row, its edit and its keywords. Never a
/// file, and never the image: album places are the image's (collection_image
/// has no variant), so they stay. Refused for one of Capture One's in a
/// mirror (`read_only`, as every write to Capture One's rows is) and for the
/// image's last present variant (`last_variant`: an image is never left
/// without one; the image itself is the trash's business).
///
/// Positions are not renumbered. The others keep theirs and their order, so
/// the next present one by position is the primary (`kPrimary`), as Capture
/// One's next variant becomes its pick. A gap is harmless: everything orders
/// by position and nothing counts on positions being 1..n, so a later
/// `variant.move` may renumber, or not. `variant.create` stays one past the
/// highest position left. A copy's variant SpektraLab deleted keeps its
/// `copy_source` row, so `capture_one.update` counts it `deleted_in_spektralab`
/// and does not bring it back, as for an album.
Json Library::variant_delete(const Json& params) {
    const std::string uuid = need_string(params, "variant");
    int64_t vid, iid;
    {
        auto s = db_.prepare("SELECT id, image_id, origin FROM variant WHERE uuid = ?");
        s.bind(1, uuid);
        if (!s.step()) throw ApiError("not_found", "no variant " + uuid);
        if (s.text(2) != "local") throw ApiError("read_only", "Capture One's variants are read-only");
        vid = s.i64(0);
        iid = s.i64(1);
    }
    Transaction t(db_);
    {
        auto s = db_.prepare("SELECT count(*) FROM variant WHERE image_id = ? AND id != ? AND origin_state = 'present'");
        s.bind(1, iid).bind(2, vid);
        s.step();
        if (s.i64(0) == 0) throw ApiError("last_variant", "the image's last variant; trash the image instead");
    }
    for (const char* sql : {"DELETE FROM edit WHERE variant_id = ?", "DELETE FROM variant_keyword WHERE variant_id = ?",
                            "DELETE FROM variant WHERE id = ?"}) {
        auto d = db_.prepare(sql);
        d.bind(1, vid);
        d.run();
    }
    std::string image;
    {
        auto s = db_.prepare("SELECT uuid FROM image WHERE id = ?");
        s.bind(1, iid);
        s.step();
        image = s.text(0);
    }
    t.commit();
    return {{"variant", uuid}, {"image", image}, {"deleted", true}, {"files_moved", false}};
}

int64_t Library::ensure_location(const std::string& dir_in) {
    std::string dir = fs::path(dir_in).lexically_normal().string();
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    if (!locations_) build_location_cache();
    auto it = locations_->by_dir.find(nfc(dir));
    if (it != locations_->by_dir.end()) {
        // Prefer SpektraLab's own row: a local add must not hang off a
        // location a sync can mark removed.
        for (int64_t id : it->second) {
            auto s = db_.prepare("SELECT origin FROM path_location WHERE id = ?");
            s.bind(1, id);
            if (s.step() && s.text(0) == "local") return id;
        }
    }
    // Inside the library (a session's folders, a catalog's Originals): stored
    // relative, so the library can move as one folder.
    std::string base = "absolute", root = "/", rel = dir;
    if (dir == path_ || is_prefix_dir(path_, dir)) {
        base = "library";
        root = "";
        rel = dir == path_ ? "" : dir.substr(path_.size() + 1);
    } else {
        rel = dir.size() > 1 ? dir.substr(1) : "";
    }
    auto ins = db_.prepare("INSERT INTO path_location(uuid, base, root, path) VALUES (?, ?, ?, ?)");
    ins.bind(1, new_uuid()).bind(2, base).bind(3, root).bind(4, rel);
    ins.run();
    int64_t id = db_.last_insert_id();
    locations_->dir[id] = dir;
    locations_->by_dir[nfc(dir)].push_back(id);
    return id;
}

int64_t Library::ensure_folder(int64_t location_id) {
    {
        auto s = db_.prepare("SELECT id FROM collection WHERE kind = 'folder' AND folder_location_id = ? AND origin = 'local'");
        s.bind(1, location_id);
        if (s.step()) return s.i64(0);
    }
    std::string mine = resolve_location(location_id);
    std::optional<int64_t> parent;
    size_t best = 0;
    auto s = db_.prepare("SELECT id, folder_location_id FROM collection WHERE kind = 'folder' AND origin = 'local'");
    while (s.step()) {
        std::string d = resolve_location(s.i64(1));
        if (is_prefix_dir(d, mine) && d.size() >= best) { best = d.size(); parent = s.i64(0); }
    }
    auto ins = db_.prepare("INSERT INTO collection(uuid, parent_id, kind, name, folder_location_id, created_at) VALUES (?, ?, 'folder', ?, ?, ?)");
    ins.bind(1, new_uuid()).bind(2, parent).bind(3, fs::path(mine).filename().string()).bind(4, location_id).bind(5, now_unix());
    ins.run();
    int64_t id = db_.last_insert_id();
    // Re-hang existing folders that live below the new one.
    auto kids = db_.prepare("SELECT id, folder_location_id FROM collection WHERE kind = 'folder' AND origin = 'local' AND id != ?");
    kids.bind(1, id);
    std::vector<int64_t> move;
    while (kids.step()) {
        std::string d = resolve_location(kids.i64(1));
        if (is_prefix_dir(mine, d)) {
            auto pp = db_.prepare("SELECT parent_id FROM collection WHERE id = ?");
            pp.bind(1, kids.i64(0));
            pp.step();
            std::optional<int64_t> cur = pp.opt_i64(0);
            std::string cur_dir;
            if (cur) {
                auto cd = db_.prepare("SELECT folder_location_id FROM collection WHERE id = ?");
                cd.bind(1, *cur);
                if (cd.step()) cur_dir = resolve_location(cd.i64(0));
            }
            if (!cur || cur_dir.size() < mine.size()) move.push_back(kids.i64(0));
        }
    }
    auto mv = db_.prepare("UPDATE collection SET parent_id = ? WHERE id = ?");
    for (int64_t k : move) { mv.bind(1, id).bind(2, k); mv.run(); }
    return id;
}

Json Library::add_images(const Json& params, bool scan) {
    if (!params.contains("items") || !params["items"].is_array()) throw ApiError("invalid_params", "'items' must be an array");
    std::string mode = params.value("mode", std::string("reference"));
    if (mode != "reference" && mode != "copy") throw ApiError("invalid_params", "mode must be 'reference' or 'copy'");
    std::optional<int64_t> album;
    if (params.contains("collection") && params["collection"].is_string()) {
        std::string kind, origin;
        album = collection_id(params["collection"].get<std::string>(), &kind, &origin);
        if (origin != "local") throw ApiError("read_only", "Capture One's albums are read-only");
        if (kind != "album") throw ApiError("invalid_params", "images are added to an album");
    }
    // When the import happened, for an import history brought in later (the
    // app moving its old library): the Recent Imports album gets this time.
    std::optional<double> import_at;
    if (params.contains("recent_import_at") && !params["recent_import_at"].is_null()) {
        if (!params["recent_import_at"].is_string() || !(import_at = parse_utc(params["recent_import_at"].get<std::string>())))
            throw ApiError("invalid_params", "recent_import_at must be a UTC ISO 8601 time (2025-11-05T04:39:00Z)");
    }
    std::string dest_rel = params.value("destination", std::string(kind_ == "session" ? "Capture" : ""));
    Json results = Json::array();
    int64_t added = 0;
    std::vector<int64_t> added_ids;
    {
    Transaction t(db_);
    const double now = now_unix();
    const bool track = meta("schema_version") == "4";
    ScanIdentity scan_identity;
    for (auto& item : params["items"]) {
        std::string path = item.is_string() ? item.get<std::string>() : item.value("path", std::string());
        Json r{{"path", path}};
        std::error_code ec;
        fs::path src = fs::absolute(fs::path(path)).lexically_normal();
        if (path.empty() || !fs::is_regular_file(src, ec)) {
            r["error"] = {{"code", "not_found"}, {"message", "not a file"}};
            results.push_back(r);
            continue;
        }
        fs::path target = src;
        if (mode == "copy") {
            // Into the library: a catalog's Originals/<yyyy>/<mm>/<dd>, a
            // session's Capture (or the given destination). Never overwrites.
            fs::path dir;
            if (!dest_rel.empty()) {
                dir = fs::path(path_) / dest_rel;
            } else {
                time_t secs = time_t(now);
                std::tm tm{};
                localtime_r(&secs, &tm);
                char buf[16];
                std::strftime(buf, sizeof buf, "%Y/%m/%d", &tm);
                dir = fs::path(path_) / "Originals" / buf;
            }
            fs::create_directories(dir);
            target = dir / src.filename();
            for (int n = 1; fs::exists(target, ec); ++n)
                target = dir / (src.stem().string() + "_" + std::to_string(n) + src.extension().string());
            fs::copy_file(src, target, ec);
            if (ec) {
                r["error"] = {{"code", "io"}, {"message", ec.message()}};
                results.push_back(r);
                continue;
            }
        }
        const auto identity = track ? scan_identity(target.string()) : std::string();
        if (!identity.empty()) {
            auto exclusion = db_.prepare(scan ? "SELECT 1 FROM scan_exclusion WHERE identity=?"
                                              : "DELETE FROM scan_exclusion WHERE identity=?");
            exclusion.bind(1, identity);
            if (exclusion.step()) continue;
        }
        Json found = lookup({{"paths", Json::array({target.string()})}})["results"][0];
        if (found["found"].get<bool>() && found["match"]["origin_state"] == "present") {
            r["image"] = found["match"]["image"];
            r["variant"] = found["match"]["variant"];
            r["existing"] = true;
            results.push_back(r);
            continue;
        }
        int64_t loc = ensure_location(target.parent_path().string());
        ensure_folder(loc);
        const Json meta_in = item.is_object() && item.contains("metadata") ? item["metadata"] : Json::object();
        std::string uuid = new_uuid(), vuuid = new_uuid();
        auto ins = db_.prepare(
            "INSERT INTO image(uuid, location_id, file_name, display_name, kind, inside_library, width, height, file_size,"
            " captured_local, imported_at, camera_make, camera_model, lens, iso, aperture, shutter, focal_length,"
            " exposure_comp, added_at, described_at) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        auto s_or_null = [&](const char* k) -> std::optional<std::string> {
            return meta_in.contains(k) && meta_in[k].is_string() ? std::optional(meta_in[k].get<std::string>()) : std::nullopt;
        };
        auto i_or_null = [&](const char* k) -> std::optional<int64_t> {
            return meta_in.contains(k) && meta_in[k].is_number() ? std::optional(meta_in[k].get<int64_t>()) : std::nullopt;
        };
        auto f_or_null = [&](const char* k) -> std::optional<double> {
            return meta_in.contains(k) && meta_in[k].is_number() ? std::optional(meta_in[k].get<double>()) : std::nullopt;
        };
        std::optional<double> captured;
        if (auto c = s_or_null("captured_local")) captured = parse_local(*c);
        ins.bind(1, uuid).bind(2, loc).bind(3, target.filename().string()).bind(4, target.stem().string())
            .bind(5, kind_for_extension(target.filename().string()))
            .bind(6, int64_t(mode == "copy" || is_prefix_dir(path_, target.string())))
            .bind(7, i_or_null("width")).bind(8, i_or_null("height"))
            .bind(9, int64_t(fs::file_size(target, ec))).bind(10, captured).bind(11, now)
            .bind(12, s_or_null("camera_make")).bind(13, s_or_null("camera_model")).bind(14, s_or_null("lens"))
            .bind(15, i_or_null("iso")).bind(16, f_or_null("aperture")).bind(17, f_or_null("shutter"))
            .bind(18, f_or_null("focal_length")).bind(19, s_or_null("exposure_comp")).bind(20, now)
            .bind(21, meta_in.empty() ? std::optional<double>() : std::optional<double>(now));
        ins.run();
        int64_t iid = db_.last_insert_id();
        if (!identity.empty()) {
            auto save = db_.prepare("INSERT INTO image_identity VALUES (?, ?)");
            save.bind(1, iid).bind(2, identity);
            save.run();
        }
        added_ids.push_back(iid);
        auto vi = db_.prepare("INSERT INTO variant(uuid, image_id, position, created_at) VALUES (?, ?, 1, ?)");
        vi.bind(1, vuuid).bind(2, iid).bind(3, now);
        vi.run();
        if (album) {
            auto ai = db_.prepare("INSERT OR IGNORE INTO collection_image(collection_id, image_id, position)"
                                  " VALUES (?, ?, (SELECT COALESCE(MAX(position), 0) + 1 FROM collection_image WHERE collection_id = ?))");
            ai.bind(1, *album).bind(2, iid).bind(3, *album);
            ai.run();
        }
        r["image"] = uuid;
        r["variant"] = vuuid;
        r["existing"] = false;
        if (mode == "copy") r["stored_at"] = target.string();
        ++added;
        results.push_back(r);
    }
    t.commit();
    }
    Json out{{"added", added}, {"results", results}};
    // Each import is a Recent Imports album, as in Capture One. A session's
    // scan and a folder's later syncs are not imports.
    if (added > 0 && params.value("recent_import", true)) {
        if (auto album = new_recent_import(added_ids, import_at)) {
            auto s = db_.prepare("SELECT uuid FROM collection WHERE id = ?");
            s.bind(1, *album);
            if (s.step()) out["recent_import"] = s.text(0);
        }
    }
    return out;
}

Json Library::collection_create(const Json& params) {
    std::string kind = need_string(params, "kind");
    if (kind != "album" && kind != "group" && kind != "project" && kind != "smart_album")
        throw ApiError("invalid_params", "kind must be album, group, project or smart_album");
    std::string name = need_string(params, "name");
    std::optional<int64_t> parent;
    if (params.contains("parent") && params["parent"].is_string()) {
        std::string pk, po;
        parent = collection_id(params["parent"].get<std::string>(), &pk, &po);
        if (po != "local") throw ApiError("read_only", "Capture One's collections are read-only; put SpektraLab's beside them");
        if (pk != "project" && pk != "group") throw ApiError("invalid_params", "a collection's parent is a project or a group");
    }
    std::optional<std::string> criteria;
    if (kind == "smart_album") {
        if (!params.contains("criteria") || !params["criteria"].is_object())
            throw ApiError("invalid_params", "a smart album needs 'criteria' (the images filter)");
        Where w;
        apply_filter(w, params["criteria"]);  // validates
        criteria = params["criteria"].dump();
    }
    std::string uuid = new_uuid();
    auto s = db_.prepare("INSERT INTO collection(uuid, parent_id, kind, name, position, criteria, criteria_format, created_at)"
                         " VALUES (?, ?, ?, ?, (SELECT COALESCE(MAX(position), 0) + 1 FROM collection WHERE parent_id IS ?), ?, ?, ?)");
    s.bind(1, uuid).bind(2, parent).bind(3, kind).bind(4, name).bind(5, parent).bind(6, criteria)
        .bind(7, criteria ? std::optional<std::string>("spklib") : std::nullopt).bind(8, now_unix());
    s.run();
    return {{"collection", uuid}};
}

Json Library::collection_update(const Json& params) {
    std::string kind, origin;
    int64_t id = collection_id(need_string(params, "collection"), &kind, &origin);
    if (origin != "local") throw ApiError("read_only", "Capture One's collections are read-only");
    Transaction t(db_);
    if (params.contains("name")) {
        auto s = db_.prepare("UPDATE collection SET name = ? WHERE id = ?");
        s.bind(1, need_string(params, "name")).bind(2, id);
        s.run();
    }
    if (params.contains("criteria")) {
        if (kind != "smart_album") throw ApiError("invalid_params", "only a smart album has criteria");
        Where w;
        apply_filter(w, params["criteria"]);
        // SpektraLab's filter now, whatever it was (a copied Capture One smart
        // album holds Capture One's criteria until it is given its own).
        auto s = db_.prepare("UPDATE collection SET criteria = ?, criteria_format = 'spklib' WHERE id = ?");
        s.bind(1, params["criteria"].dump()).bind(2, id);
        s.run();
    }
    if (params.contains("parent")) {
        std::optional<int64_t> parent;
        if (params["parent"].is_string()) {
            std::string pk, po;
            parent = collection_id(params["parent"].get<std::string>(), &pk, &po);
            if (po != "local") throw ApiError("read_only", "Capture One's collections are read-only");
            if (pk != "project" && pk != "group") throw ApiError("invalid_params", "a collection's parent is a project or a group");
            for (std::optional<int64_t> a = parent; a;) {
                if (*a == id) throw ApiError("invalid_params", "a collection cannot be inside itself");
                auto s = db_.prepare("SELECT parent_id FROM collection WHERE id = ?");
                s.bind(1, *a);
                a = s.step() ? s.opt_i64(0) : std::nullopt;
            }
        }
        auto s = db_.prepare("UPDATE collection SET parent_id = ? WHERE id = ?");
        s.bind(1, parent).bind(2, id);
        s.run();
    }
    if (params.contains("position")) {
        auto s = db_.prepare("UPDATE collection SET position = ? WHERE id = ?");
        s.bind(1, params["position"].get<int64_t>()).bind(2, id);
        s.run();
    }
    t.commit();
    return {{"collection", params["collection"]}};
}

Json Library::collection_delete(const Json& params) {
    require_own_library();
    std::string kind, origin;
    int64_t id = collection_id(need_string(params, "collection"), &kind, &origin);
    if (origin != "local") throw ApiError("read_only", "Capture One's collections are read-only");
    if (kind == "folder") throw ApiError("invalid_params", "a folder is where images are; it goes when they do");
    Transaction t(db_);
    std::vector<int64_t> all{id};
    for (size_t k = 0; k < all.size(); ++k) {
        auto s = db_.prepare("SELECT id FROM collection WHERE parent_id = ?");
        s.bind(1, all[k]);
        while (s.step()) all.push_back(s.i64(0));
    }
    if (all.size() > 1 && !params.value("recursive", false))
        throw ApiError("invalid_params", "the collection holds others; pass recursive: true");
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        auto d = db_.prepare("DELETE FROM collection WHERE id = ?");
        d.bind(1, *it);
        d.run();
    }
    t.commit();
    return {{"deleted", all.size()}, {"images_deleted", 0}};
}

Json Library::collection_add(const Json& params) {
    std::string kind, origin;
    int64_t id = collection_id(need_string(params, "collection"), &kind, &origin);
    if (origin != "local") throw ApiError("read_only", "Capture One's albums are read-only");
    if (kind != "album") throw ApiError("invalid_params", "images are added to an album");
    Transaction t(db_);
    auto s = db_.prepare("INSERT OR IGNORE INTO collection_image(collection_id, image_id, position)"
                         " VALUES (?1, ?2, (SELECT COALESCE(MAX(position), 0) + 1 FROM collection_image WHERE collection_id = ?1))");
    int64_t n = 0;
    for (auto& u : string_list(params, "images")) {
        s.bind(1, id).bind(2, image_id(u));
        s.run();
        n += db_.changes();
    }
    t.commit();
    return {{"added", n}};
}

Json Library::collection_remove(const Json& params) {
    std::string kind, origin;
    int64_t id = collection_id(need_string(params, "collection"), &kind, &origin);
    if (origin != "local") throw ApiError("read_only", "Capture One's albums are read-only");
    Transaction t(db_);
    auto s = db_.prepare("DELETE FROM collection_image WHERE collection_id = ? AND image_id = ?");
    int64_t n = 0;
    for (auto& u : string_list(params, "images")) {
        s.bind(1, id).bind(2, image_id(u));
        s.run();
        n += db_.changes();
    }
    t.commit();
    return {{"removed", n}};
}

Json Library::relink_location(const Json& params) {
    std::string uuid = need_string(params, "location");
    auto s = db_.prepare("SELECT id, base FROM path_location WHERE uuid = ?");
    s.bind(1, uuid);
    if (!s.step()) throw ApiError("not_found", "no location " + uuid);
    if (s.text(1) != "absolute") throw ApiError("invalid_params", "only an absolute location can be relinked; a relative one moves with its library");
    const int64_t id = s.i64(0);
    if (!locations_) build_location_cache();
    Transaction t(db_);
    auto set = db_.prepare("UPDATE path_location SET relinked_dir = ? WHERE id = ?");
    Json changed = Json::array();
    if (params.contains("path") && params["path"].is_null()) {
        set.bind(1, nullptr).bind(2, id);
        set.run();
        changed.push_back(uuid);
    } else {
        // "Locate this folder": the user shows where one folder went, and the
        // part of its path that changed is changed for every location under
        // the same old prefix -- a renamed volume is found in one step. Only
        // SpektraLab's own column moves; Capture One's root and path stay.
        std::string old_dir = resolve_location(id);
        std::string new_dir = fs::path(need_string(params, "path")).lexically_normal().string();
        while (new_dir.size() > 1 && new_dir.back() == '/') new_dir.pop_back();
        std::error_code ec;
        if (!fs::is_directory(new_dir, ec)) throw ApiError("not_found", "no folder at " + new_dir);
        std::string old_prefix = old_dir, new_prefix = new_dir;
        while (true) {
            fs::path a(old_prefix), b(new_prefix);
            if (a.filename() != b.filename() || a.filename().empty() || !a.has_parent_path() || !b.has_parent_path() ||
                a.parent_path() == a || b.parent_path() == b)
                break;
            old_prefix = a.parent_path().string();
            new_prefix = b.parent_path().string();
        }
        bool all = params.value("all_matching", true);
        auto q = db_.prepare("SELECT id, uuid FROM path_location WHERE base = 'absolute'");
        while (q.step()) {
            std::string d = resolve_location(q.i64(0));
            if (q.i64(0) != id && !(all && (d == old_prefix || is_prefix_dir(old_prefix, d)))) continue;
            std::string moved = new_prefix + d.substr(old_prefix.size());
            set.bind(1, moved).bind(2, q.i64(0));
            set.run();
            changed.push_back(q.text(1));
        }
    }
    t.commit();
    locations_.reset();
    std::error_code ec;
    std::string dir = resolve_location(id);
    return {{"location", uuid}, {"path", dir}, {"online", fs::is_directory(dir, ec)}, {"relinked", changed}};
}

// --- a SpektraLab session's folders ------------------------------------------------------------

void Library::require_session() {
    if (kind_ != "session") throw ApiError("invalid_params", "this is a catalog, not a session");
    // A session mirrored from Capture One would be Capture One's folder:
    // moving its files is write-back, and write-back is not in v2.0.0.
    if (meta("origin_kind", "none") != "none") throw ApiError("read_only", "a Capture One session's files are Capture One's");
}

std::optional<int64_t> Library::role_location(const std::string& role) {
    auto s = db_.prepare("SELECT location_id FROM session_folder WHERE role = ?");
    s.bind(1, role);
    if (s.step()) return s.i64(0);
    return std::nullopt;
}

void Library::reconcile_intents() {
    // A move is written as an intent, then the rename, then the row. A crash
    // between the rename and the row leaves an intent whose file is already
    // at `to`: finish it. One whose file is still at `from` never happened.
    std::vector<std::tuple<int64_t, int64_t, std::string, std::string, int64_t>> pending;
    {
        auto s = db_.prepare("SELECT id, image_id, from_path, to_path, to_location_id FROM fs_intent");
        while (s.step()) pending.emplace_back(s.i64(0), s.i64(1), s.text(2), s.text(3), s.i64(4));
    }
    if (pending.empty()) return;
    Transaction t(db_);
    for (auto& [id, image, from, to, loc] : pending) {
        std::error_code ec;
        if (fs::exists(to, ec) && !fs::exists(from, ec)) {
            auto u = db_.prepare("UPDATE image SET previous_location_id = location_id, location_id = ?, file_name = ? WHERE id = ?");
            u.bind(1, loc).bind(2, fs::path(to).filename().string()).bind(3, image);
            u.run();
        }
        auto d = db_.prepare("DELETE FROM fs_intent WHERE id = ?");
        d.bind(1, id);
        d.run();
    }
    t.commit();
}

Json Library::session_folders(const Json&) {
    if (kind_ != "session") throw ApiError("invalid_params", "this is a catalog, not a session");
    if (!locations_) build_location_cache();
    std::map<int64_t, std::string> roles;
    {
        auto s = db_.prepare("SELECT role, location_id FROM session_folder");
        while (s.step()) roles[s.i64(1)] = s.text(0);
    }
    Json out = Json::array();
    auto s = db_.prepare("SELECT l.id, l.uuid, l.base, (SELECT count(*) FROM image i WHERE i.location_id = l.id AND i.origin_state = 'present')"
                         " FROM path_location l ORDER BY l.id");
    while (s.step()) {
        std::string dir = resolve_location(s.i64(0));
        std::error_code ec;
        Json j{{"location", s.text(1)}, {"path", dir},
               {"relative_path", dir == path_ ? std::string() : is_prefix_dir(path_, dir) ? dir.substr(path_.size() + 1) : std::string()},
               {"role", roles.count(s.i64(0)) ? Json(roles[s.i64(0)]) : Json(nullptr)},
               {"outside_session", s.text(2) != "library"}, {"exists", fs::is_directory(dir, ec)}, {"image_count", s.i64(3)}};
        out.push_back(std::move(j));
    }
    return {{"root", path_}, {"folders", out}};
}

Json Library::session_scan(const Json& params) {
    // The files pass: what Finder, a tethered camera or a card copy put into
    // the session's folders since the last look. Adds by reference -- the
    // files are already in the session -- and reports what has gone missing
    // without marking anything (the app decides; an unplugged disk is not a
    // deletion).
    require_session();
    static const std::set<std::string> skip_ext = {"spksession", "json", "xmp", "cos", "txt"};
    std::vector<std::string> found;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(path_, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const auto& p = it->path();
        std::string name = p.filename().string();
        if (!name.empty() && name[0] == '.') {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        if (name.find(".spksession") != std::string::npos) continue;
        std::string kind = kind_for_extension(name);
        if (kind == "other" || skip_ext.count(lower_ext(name))) continue;
        found.push_back(p.string());
    }
    std::sort(found.begin(), found.end());
    Json items = Json::array();
    for (auto& f : found) items.push_back(f);
    Json added = add_images({{"items", items}, {"mode", "reference"}, {"recent_import", false}}, true);
    int64_t missing = 0;
    {
        if (!locations_) build_location_cache();
        auto s = db_.prepare("SELECT location_id, file_name FROM image WHERE origin_state = 'present'");
        while (s.step()) {
            struct stat st {};
            if (::stat(join_path(resolve_location(s.i64(0)), s.text(1)).c_str(), &st) != 0) ++missing;
        }
    }
    (void)params;
    return {{"seen", found.size()}, {"added", added["added"]}, {"missing", missing}};
}

Json Library::move_image(int64_t image_id, int64_t to_location, const std::string& op, bool suffix) {
    std::string from, name;
    int64_t from_loc;
    {
        auto s = db_.prepare("SELECT location_id, file_name, uuid FROM image WHERE id = ?");
        s.bind(1, image_id);
        if (!s.step()) throw ApiError("not_found", "no image");
        from_loc = s.i64(0);
        name = s.text(1);
        from = join_path(resolve_location(from_loc), name);
    }
    if (from_loc == to_location) return {{"from", from}, {"to", from}, {"moved", false}};
    std::string dir = resolve_location(to_location);
    if (!is_prefix_dir(path_, from) || !is_prefix_dir(path_, dir))
        throw ApiError("invalid_params", "only files inside the session folder are moved");
    fs::path target = fs::path(dir) / name;
    std::error_code ec;
    for (int n = 1; suffix && fs::exists(target, ec); ++n)
        target = fs::path(dir) / (fs::path(name).stem().string() + " (" + std::to_string(n) + ")" + fs::path(name).extension().string());
    if (fs::exists(target, ec)) return {{"from", from}, {"to", target.string()}, {"moved", false}, {"conflict", true}};
    fs::create_directories(dir, ec);
    int64_t intent;
    {
        auto s = db_.prepare("INSERT INTO fs_intent(op, image_id, from_path, to_path, to_location_id, at) VALUES (?, ?, ?, ?, ?, ?)");
        s.bind(1, op).bind(2, image_id).bind(3, from).bind(4, target.string()).bind(5, to_location).bind(6, now_unix());
        s.run();
        intent = db_.last_insert_id();
    }
#ifdef __APPLE__
    // RENAME_EXCL: never replace a file that appeared since the check above.
    int rc = ::renamex_np(from.c_str(), target.c_str(), RENAME_EXCL);
#else
    int rc = ::rename(from.c_str(), target.c_str());
#endif
    if (rc != 0) {
        int e = errno;
        auto d = db_.prepare("DELETE FROM fs_intent WHERE id = ?");
        d.bind(1, intent);
        d.run();
        if (e == EXDEV) throw ApiError("cross_volume", "the destination is on another disk");
        if (e == EEXIST) return {{"from", from}, {"to", target.string()}, {"moved", false}, {"conflict", true}};
        if (e == ENOENT) throw ApiError("not_found", "the file is not where the library says: " + from);
        throw ApiError("io", std::string("rename failed: ") + std::strerror(e));
    }
    auto u = db_.prepare("UPDATE image SET previous_location_id = location_id, location_id = ?, file_name = ? WHERE id = ?");
    u.bind(1, to_location).bind(2, target.filename().string()).bind(3, image_id);
    u.run();
    auto d = db_.prepare("DELETE FROM fs_intent WHERE id = ?");
    d.bind(1, intent);
    d.run();
    return {{"from", from}, {"to", target.string()}, {"moved", true}};
}

Json Library::session_move(const Json& params) {
    require_session();
    std::string to = need_string(params, "to");
    std::optional<int64_t> loc = role_location(to);
    if (!loc) {
        // Not a role: a folder inside the session, relative to its root.
        fs::path dir = fs::path(path_) / to;
        if (to.find("..") != std::string::npos) throw ApiError("invalid_params", "'to' must stay inside the session");
        loc = ensure_location(dir.string());
    }
    bool suffix = params.value("on_conflict", std::string("fail")) == "suffix";
    Json moved = Json::array(), conflicts = Json::array();
    for (auto& u : string_list(params, "images")) {
        int64_t id = image_id(u);
        Transaction t(db_);
        Json r = move_image(id, *loc, "move", suffix);
        t.commit();
        r["image"] = u;
        (r.value("conflict", false) ? conflicts : moved).push_back(r);
    }
    return {{"moved", moved}, {"conflicts", conflicts}};
}

Json Library::session_restore(const Json& params) {
    require_session();
    bool suffix = params.value("on_conflict", std::string("fail")) == "suffix";
    Json moved = Json::array(), conflicts = Json::array();
    for (auto& u : string_list(params, "images")) {
        int64_t id = image_id(u);
        auto s = db_.prepare("SELECT previous_location_id FROM image WHERE id = ?");
        s.bind(1, id);
        s.step();
        std::optional<int64_t> back = s.opt_i64(0);
        if (!back) back = role_location("capture");
        Transaction t(db_);
        Json r = move_image(id, *back, "restore", suffix);
        t.commit();
        r["image"] = u;
        (r.value("conflict", false) ? conflicts : moved).push_back(r);
    }
    return {{"moved", moved}, {"conflicts", conflicts}};
}

Json Library::session_trash_plan(const Json&) {
    // spklib never deletes a photograph. It names what is in the session's
    // Trash; the app moves those files to the macOS Trash
    // (FileManager.trashItem) and then commits the paths it actually moved.
    require_session();
    auto trash = role_location("trash");
    if (!trash) throw ApiError("not_found", "the session has no Trash folder");
    Json out = Json::array();
    auto s = db_.prepare("SELECT uuid, file_name FROM image WHERE location_id = ? AND origin_state = 'present' ORDER BY file_name");
    s.bind(1, *trash);
    std::string dir = resolve_location(*trash);
    while (s.step()) out.push_back({{"image", s.text(0)}, {"path", join_path(dir, s.text(1))}});
    return {{"files", out}};
}

Json Library::session_trash_commit(const Json& params) {
    require_session();
    auto trash = role_location("trash");
    if (!trash) throw ApiError("not_found", "the session has no Trash folder");
    std::string dir = resolve_location(*trash);
    int64_t dropped = 0;
    Json refused = Json::array();
    Transaction t(db_);
    for (auto& p : string_list(params, "removed_paths")) {
        fs::path fp(p);
        std::error_code ec;
        // Only a file that really left the session's Trash folder loses its row.
        if (nfc(fp.parent_path().string()) != nfc(dir) || fs::exists(fp, ec)) { refused.push_back(p); continue; }
        auto s = db_.prepare("SELECT id FROM image WHERE location_id = ? AND file_name = ?");
        s.bind(1, *trash).bind(2, fp.filename().string());
        if (!s.step()) { refused.push_back(p); continue; }
        int64_t id = s.i64(0);
        // As images.remove does: a variant's edit and keywords go before it (foreign keys are on).
        for (const char* sql : {"DELETE FROM edit WHERE variant_id IN (SELECT id FROM variant WHERE image_id = ?)",
                                "DELETE FROM variant_keyword WHERE variant_id IN (SELECT id FROM variant WHERE image_id = ?)",
                                "DELETE FROM variant WHERE image_id = ?", "DELETE FROM collection_image WHERE image_id = ?",
                                "DELETE FROM fs_intent WHERE image_id = ?", "DELETE FROM image WHERE id = ?"}) {
            auto d = db_.prepare(sql);
            d.bind(1, id);
            d.run();
        }
        ++dropped;
    }
    t.commit();
    return {{"dropped", dropped}, {"refused", refused}};
}

// --- facets -------------------------------------------------------------------------------------

Json Library::facets(const Json& params) {
    const Json p = params.is_object() ? params : Json::object();
    const Json filter = p.contains("filter") && p["filter"].is_object() ? p["filter"] : Json::object();
    // A facet's counts ignore the facet's own filter keys: ticking 3 stars
    // still shows how many 4 and 5 there are.
    struct Join {
        std::string sql;
        std::vector<Val> binds;  ///< before the WHERE's, as the SQL reads
        Join(const char* s = "") : sql(s) {}
        Join(std::string s, std::vector<Val> b) : sql(std::move(s)), binds(std::move(b)) {}
    };
    auto run = [&](const std::vector<const char*>& own, const std::string& select, const Join& join,
                   const std::string& group) {
        Json q = p;
        Json f = filter;
        for (auto k : own) f.erase(k);
        q["filter"] = f;
        Where w;
        scope(q, w);
        auto s = db_.prepare("SELECT " + select + " FROM image i " + kPrimary + " " + join.sql + " WHERE " + w.sql +
                             (group.empty() ? std::string() : " GROUP BY " + group));
        int n = 1;
        for (auto& b : join.binds) bind_val(s, n++, b);
        for (auto& b : w.binds) bind_val(s, n++, b);
        return s;
    };
    Json out;
    {
        auto s = run({}, "count(*)", "", "");
        s.step();
        out["total"] = s.i64(0);
    }
    // Rating, colour tag and keyword are counted per image under each value
    // one of its present variants has (0.4.0), as the filter matches them: an
    // image with a 0-star and a 4-star variant counts once under 0 and once
    // under 4, so these counts may add up to more than `total`. Under the
    // other variant keys' filter only the variants that match it count: with
    // purple ticked, the rating facet counts purple variants' stars, which is
    // what ticking a star then finds. No present variant: the primary's absent
    // values (0 stars, no tag, no keyword).
    auto per_variant = [&](const std::vector<const char*>& own, const char* how) {
        Json rest = filter;
        for (auto k : own) rest.erase(k);
        std::vector<Val> binds;
        std::string m = variant_match(rest, "fv", binds);
        return Join(std::string(how) + " JOIN variant fv ON fv.image_id = i.id AND fv.origin_state = 'present'" +
                        (m.empty() ? "" : " AND " + m),
                    std::move(binds));
    };
    if (meta("schema_version") == "4") {
        const std::vector<const char*> own = {"rejected"};
        auto s = run(own, "count(DISTINCT CASE WHEN fv.rejected=1 THEN i.id END)", per_variant(own, "INNER"), "");
        s.step();
        out["rejected"] = s.i64(0);
    }
    {
        Json a = Json::array();
        const std::vector<const char*> own = {"min_rating", "max_rating", "ratings"};
        auto s = run(own, "COALESCE(fv.rating, fv.origin_rating, 0), count(DISTINCT i.id)", per_variant(own, "LEFT"), "1 ORDER BY 1 DESC");
        while (s.step()) a.push_back({{"value", s.i64(0)}, {"count", s.i64(1)}});
        out["rating"] = a;
    }
    {
        Json a = Json::array();
        const std::vector<const char*> own = {"color_tags"};
        auto s = run(own, "COALESCE(fv.color_tag, fv.origin_color_tag, 0), count(DISTINCT i.id)", per_variant(own, "LEFT"), "1 ORDER BY 1");
        while (s.step()) a.push_back({{"value", s.i64(0)}, {"count", s.i64(1)}});
        out["color_tag"] = a;
    }
    {
        Json a = Json::array();
        auto s = run({"kinds"}, "i.kind, count(*)", "", "1 ORDER BY 2 DESC");
        while (s.step()) a.push_back({{"value", s.text(0)}, {"count", s.i64(1)}});
        out["kind"] = a;
    }
    {
        // The camera's wall clock, as stored: strftime reads it as UTC, which
        // is exactly the floating time it is.
        Json years = Json::array(), months = Json::array(), days = Json::array();
        int64_t undated = 0;
        auto s = run({"captured_from", "captured_to"},
                     "strftime('%Y-%m-%d', i.captured_local, 'unixepoch'), count(*)", "", "1 ORDER BY 1");
        std::map<std::string, int64_t> y, m;
        while (s.step()) {
            if (s.is_null(0)) { undated += s.i64(1); continue; }
            std::string d = s.text(0);
            days.push_back({{"value", d}, {"count", s.i64(1)}});
            y[d.substr(0, 4)] += s.i64(1);
            m[d.substr(0, 7)] += s.i64(1);
        }
        for (auto& [k, n] : y) years.push_back({{"value", k}, {"count", n}});
        for (auto& [k, n] : m) months.push_back({{"value", k}, {"count", n}});
        out["captured"] = {{"years", years}, {"months", months}, {"days", days}, {"undated", undated}};
    }
    {
        Json a = Json::array();
        auto s = run({"camera_model", "camera_models"}, "i.camera_model, MAX(i.camera_make), count(*)", "", "1 ORDER BY 3 DESC, 1");
        while (s.step()) a.push_back({{"value", opt(s.opt_text(0))}, {"make", opt(s.opt_text(1))}, {"count", s.i64(2)}});
        out["camera"] = a;
    }
    {
        Json a = Json::array();
        auto s = run({"lenses"}, "i.lens, count(*)", "", "1 ORDER BY 2 DESC, 1");
        while (s.step()) a.push_back({{"value", opt(s.opt_text(0))}, {"count", s.i64(1)}});
        out["lens"] = a;
    }
    {
        Json a = Json::array();
        const std::vector<const char*> own = {"keywords"};
        Join j = per_variant(own, "");
        j.sql += " JOIN variant_keyword vk ON vk.variant_id = fv.id";
        auto s = run(own, "vk.keyword, count(DISTINCT i.id)", j, "1 ORDER BY 2 DESC, 1");
        while (s.step()) a.push_back({{"value", s.text(0)}, {"count", s.i64(1)}});
        out["keyword"] = a;
    }
    {
        auto s = run({"has_edit"},
                     "EXISTS (SELECT 1 FROM edit e JOIN variant ev ON ev.id = e.variant_id WHERE ev.image_id = i.id), count(*)",
                     "", "1");
        int64_t yes = 0, no = 0;
        while (s.step()) (s.i64(0) ? yes : no) += s.i64(1);
        out["edited"] = {{"yes", yes}, {"no", no}};
    }
    {
        auto s = run({"described"}, "i.described_at IS NULL, count(*)", "", "1");
        int64_t pending = 0;
        while (s.step()) if (s.i64(0)) pending += s.i64(1);
        out["undescribed"] = pending;
    }
    return out;
}

// --- what the app read of a file ------------------------------------------------------------------

Json Library::describe(const Json& params) {
    if (!params.contains("items") || !params["items"].is_array()) throw ApiError("invalid_params", "'items' must be an array");
    Json results = Json::array();
    int64_t updated = 0;
    Transaction t(db_);
    auto up = db_.prepare(
        "UPDATE image SET captured_local = COALESCE(?1, captured_local), width = COALESCE(?2, width),"
        " height = COALESCE(?3, height), camera_make = COALESCE(?4, camera_make), camera_model = COALESCE(?5, camera_model),"
        " lens = COALESCE(?6, lens), iso = COALESCE(?7, iso), aperture = COALESCE(?8, aperture),"
        " shutter = COALESCE(?9, shutter), focal_length = COALESCE(?10, focal_length),"
        " exposure_comp = COALESCE(?11, exposure_comp), described_at = ?12 WHERE id = ?13");
    const double now = now_unix();
    for (auto& item : params["items"]) {
        std::string uuid = item.is_object() ? item.value("image", std::string()) : std::string();
        Json r{{"image", uuid}};
        auto s = db_.prepare("SELECT id, origin FROM image WHERE uuid = ?");
        s.bind(1, uuid);
        if (uuid.empty() || !s.step()) { r["error"] = {{"code", "not_found"}, {"message", "no image " + uuid}}; results.push_back(r); continue; }
        if (s.text(1) != "local") {
            r["error"] = {{"code", "read_only"}, {"message", "Capture One's image; its metadata is Capture One's"}};
            results.push_back(r);
            continue;
        }
        const Json m = item.contains("metadata") && item["metadata"].is_object() ? item["metadata"] : Json::object();
        auto str = [&](const char* k) { return m.contains(k) && m[k].is_string() ? std::optional(m[k].get<std::string>()) : std::nullopt; };
        auto num = [&](const char* k) { return m.contains(k) && m[k].is_number() ? std::optional(m[k].get<double>()) : std::nullopt; };
        auto in = [&](const char* k) { return m.contains(k) && m[k].is_number() ? std::optional(m[k].get<int64_t>()) : std::nullopt; };
        std::optional<double> captured;
        if (auto c = str("captured_local")) captured = parse_local(*c);
        up.bind(1, captured).bind(2, in("width")).bind(3, in("height")).bind(4, str("camera_make"))
            .bind(5, str("camera_model")).bind(6, str("lens")).bind(7, in("iso")).bind(8, num("aperture"))
            .bind(9, num("shutter")).bind(10, num("focal_length")).bind(11, str("exposure_comp")).bind(12, now)
            .bind(13, s.i64(0));
        up.run();
        ++updated;
        results.push_back(r);
    }
    t.commit();
    return {{"updated", updated}, {"results", results}};
}

// --- Recent Imports -----------------------------------------------------------------------------

std::optional<int64_t> Library::new_recent_import(const std::vector<int64_t>& images, std::optional<double> at) {
    if (images.empty()) return std::nullopt;
    const double now = at.value_or(now_unix());
    std::optional<int64_t> found;
    {
        auto r = db_.prepare("SELECT id FROM collection WHERE kind = 'recent_imports' AND origin = 'local' LIMIT 1");
        if (r.step()) found = r.i64(0);
    }
    if (!found && meta("origin_kind", "none") != "none") {
        // A Capture One mirror takes imports as a SpektraLab catalog does. Capture One's own Recent
        // Imports row is Capture One's, so SpektraLab's imports get a row of SpektraLab's beside it, made
        // the first time, under the mirror's root. A sync writes only rows
        // whose origin is capture_one, so this one and its albums outlive every sync.
        auto root = db_.prepare("SELECT id FROM collection WHERE kind = 'root' ORDER BY origin = 'local' DESC, id LIMIT 1");
        std::optional<int64_t> root_id;
        if (root.step()) root_id = root.i64(0);
        auto mk = db_.prepare("INSERT INTO collection(uuid, parent_id, kind, name, position, created_at) VALUES"
                              " (?, ?, 'recent_imports', 'Recent Imports', 1, ?)");
        mk.bind(1, new_uuid()).bind(2, root_id).bind(3, now_unix());
        mk.run();
        found = db_.last_insert_id();
    }
    if (!found) return std::nullopt;
    const int64_t parent = *found;
    // Named in this Mac's local time, as Capture One names them; the app can
    // spell `created_at` (UTC) in its own language instead.
    time_t secs = time_t(now);
    std::tm tm{};
    localtime_r(&secs, &tm);
    char name[32];
    std::strftime(name, sizeof name, "%Y-%m-%d %H:%M", &tm);
    Transaction t(db_);
    auto ins = db_.prepare("INSERT INTO collection(uuid, parent_id, kind, name, position, created_at) VALUES"
                           " (?, ?, 'album', ?, (SELECT COALESCE(MAX(position), 0) + 1 FROM collection WHERE parent_id = ?), ?)");
    ins.bind(1, new_uuid()).bind(2, parent).bind(3, name).bind(4, parent).bind(5, now);
    ins.run();
    const int64_t album = db_.last_insert_id();
    auto add = db_.prepare("INSERT OR IGNORE INTO collection_image(collection_id, image_id, position) VALUES (?, ?, ?)");
    int64_t n = 0;
    for (int64_t id : images) { add.bind(1, album).bind(2, id).bind(3, ++n); add.run(); }
    // The 20 newest are kept, as Capture One keeps a handful; an album that
    // goes takes no image with it.
    auto old = db_.prepare("SELECT id FROM collection WHERE parent_id = ? ORDER BY created_at DESC, id DESC LIMIT -1 OFFSET 20");
    old.bind(1, parent);
    std::vector<int64_t> drop;
    while (old.step()) drop.push_back(old.i64(0));
    bool kept = true;
    for (int64_t id : drop) {
        auto d = db_.prepare("DELETE FROM collection_image WHERE collection_id = ?");
        d.bind(1, id);
        d.run();
        auto dc = db_.prepare("DELETE FROM collection WHERE id = ?");
        dc.bind(1, id);
        dc.run();
        if (id == album) kept = false;  // an old import, older than the 20 kept
    }
    if (at) {
        // An import from the past goes where its time puts it: the albums are
        // numbered oldest first, as imports made one after another are.
        auto ord = db_.prepare("SELECT id FROM collection WHERE parent_id = ? ORDER BY created_at, id");
        ord.bind(1, parent);
        std::vector<int64_t> ids;
        while (ord.step()) ids.push_back(ord.i64(0));
        auto pos = db_.prepare("UPDATE collection SET position = ? WHERE id = ? AND position IS NOT ?1");
        int64_t p = 0;
        for (int64_t id : ids) { pos.bind(1, ++p).bind(2, id); pos.run(); }
    }
    t.commit();
    if (!kept) return std::nullopt;
    return album;
}

// --- referenced folders kept in step --------------------------------------------------------------

std::vector<int64_t> Library::locations_under(const std::string& root, bool recursive) {
    if (!locations_) build_location_cache();
    std::vector<int64_t> out;
    for (auto& [id, dir] : locations_->dir)
        if (nfc(dir) == nfc(root) || (recursive && is_prefix_dir(nfc(root), nfc(dir)))) out.push_back(id);
    return out;
}

Json Library::sync_tree(const std::string& root, bool recursive, const std::set<std::string>& skip, bool recent_import) {
    auto t0 = std::chrono::steady_clock::now();
    std::error_code ec;
    Json report{{"path", root}};
    // A folder that is not there is a disk that is away, never a deletion:
    // nothing is marked.
    if (!fs::is_directory(root, ec)) {
        report["offline"] = true;
        return report;
    }
    report["offline"] = false;

    // 1. The pictures in the folder now. Hidden files, other libraries'
    //    packages and the names in `skip` (a Capture One session's
    //    `CaptureOne` caches) are not walked.
    std::vector<std::string> files;
    auto take = [&](const fs::directory_entry& e, bool& descend) {
        descend = false;
        std::string name = e.path().filename().string();
        if (name.empty() || name[0] == '.') return;
        std::error_code ec2;
        if (e.is_directory(ec2)) {
            descend = !skip.count(name) && !is_library_package(e.path());
            return;
        }
        if (!e.is_regular_file(ec2) || name.find(".spksession") != std::string::npos) return;
        std::string k = kind_for_extension(name);
        if (k == "raw" || k == "raster") files.push_back(e.path().string());
    };
    if (recursive) {
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            bool descend = false;
            take(*it, descend);
            if (!descend && it->is_directory(ec)) it.disable_recursion_pending();
            ec.clear();
        }
    } else {
        for (auto& e : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
            bool descend;
            take(e, descend);
        }
    }
    std::sort(files.begin(), files.end());

    // 2. What the library has there: SpektraLab's rows, by path.
    struct Known {
        int64_t id;
        std::string state, name;
        std::optional<int64_t> size;
        bool trashed;
        bool seen = false;
    };
    std::vector<Known> known;
    std::unordered_map<std::string, size_t> by_path;
    {
        auto locs = locations_under(root, recursive);
        std::string in;
        for (auto id : locs) in += (in.empty() ? "" : ",") + std::to_string(id);
        if (!in.empty()) {
            auto s = db_.prepare("SELECT id, origin_state, file_size, file_name, location_id, COALESCE(trashed,origin_trashed) FROM image"
                                 " WHERE origin = 'local' AND location_id IN (" + in + ")");
            while (s.step()) {
                by_path[nfc(join_path(resolve_location(s.i64(4)), s.text(3)))] = known.size();
                known.push_back({s.i64(0), s.text(1), s.text(3), s.opt_i64(2), s.i64(5) != 0});
            }
        }
    }

    int64_t unchanged = 0, updated = 0, restored = 0, moved = 0, removed = 0;
    Json moved_list = Json::array();
    std::vector<std::string> to_add;
    {
        Transaction t(db_);
        auto restore = db_.prepare("UPDATE image SET origin_state = 'present' WHERE id = ?");
        auto resize = db_.prepare("UPDATE image SET file_size = ? WHERE id = ?");
        const bool track = meta("schema_version") == "4";
        ScanIdentity scan_identity;
        std::set<std::string> excluded;
        if (track) {
            auto q = db_.prepare("SELECT identity FROM scan_exclusion");
            while (q.step()) excluded.insert(q.text(0));
        }
        auto matches = [&](const Known& k, const std::string& identity) {
            if (!track) return !k.trashed;
            auto q = db_.prepare("SELECT identity FROM image_identity WHERE image_id=?");
            q.bind(1, k.id);
            if (!q.step() || identity.empty()) return !k.trashed;
            return q.text(0) == identity;
        };
        auto rm = db_.prepare("UPDATE image SET origin_state = 'removed' WHERE id = ?");
        std::vector<std::string> fresh;
        for (auto& f : files) {
            auto it = by_path.find(nfc(f));
            if (it == by_path.end()) { fresh.push_back(f); continue; }
            Known& k = known[it->second];
            k.seen = true;
            bool touched = false;
            // Check exclusions before reviving a path, including an old path
            // occupied by a forgotten original between consecutive scans.
            if (!excluded.empty() || (track && k.state != "present")) {
                const auto identity = scan_identity(f);
                if (excluded.count(identity)) {
                    if (k.state == "present" && !k.trashed) { rm.bind(1, k.id); rm.run(); ++removed; }
                    continue;
                }
                if (k.state != "present" && k.trashed && !matches(k, identity)) continue;
                // Bind the new file when the path becomes live again. Trash
                // keeps the identity captured before any replacement.
                if (track && !k.trashed && k.state != "present") {
                    auto clear = db_.prepare("DELETE FROM image_identity WHERE image_id=?");
                    clear.bind(1, k.id);
                    clear.run();
                    if (!identity.empty()) {
                        auto save = db_.prepare("INSERT INTO image_identity VALUES (?, ?)");
                        save.bind(1, k.id).bind(2, identity);
                        save.run();
                    }
                }
            }
            if (k.state != "present") { restore.bind(1, k.id); restore.run(); ++restored; touched = true; }
            int64_t size = int64_t(fs::file_size(f, ec));
            if (!ec && k.size && *k.size != size) { resize.bind(1, size).bind(2, k.id); resize.run(); ++updated; touched = true; }
            ec.clear();
            if (!touched) ++unchanged;
        }
        // Gone from where the library had them. A file that is still there
        // but was not walked (a skipped folder) is not gone.
        std::map<std::pair<std::string, int64_t>, std::vector<size_t>> vanished;
        for (auto& [path, i] : by_path) {
            Known& k = known[i];
            if (k.seen || k.state != "present") continue;
            struct stat st {};
            if (::stat(path.c_str(), &st) == 0) continue;
            vanished[{nfc(k.name), k.size.value_or(-1)}].push_back(i);
        }
        // Moved: a new file whose name and size are those of exactly one
        // file that went. The row follows it, so its variants, rating,
        // albums and edit stay with the photograph.
        auto mv = db_.prepare("UPDATE image SET previous_location_id = location_id, location_id = ?, file_name = ?,"
                              " origin_state = 'present' WHERE id = ?");
        for (auto& f : fresh) {
            // An excluded file must not absorb a vanished namesake via move detection.
            const auto identity = track && !vanished.empty() ? scan_identity(f) : std::string();
            if (excluded.count(identity)) continue;
            fs::path fp(f);
            int64_t size = int64_t(fs::file_size(fp, ec));
            if (ec) { ec.clear(); to_add.push_back(f); continue; }
            auto v = vanished.find({nfc(fp.filename().string()), size});
            if (v == vanished.end() || v->second.size() != 1) { to_add.push_back(f); continue; }
            Known& k = known[v->second[0]];
            if (!matches(k, identity)) { to_add.push_back(f); continue; }
            int64_t loc = ensure_location(fp.parent_path().string());
            ensure_folder(loc);
            mv.bind(1, loc).bind(2, fp.filename().string()).bind(3, k.id);
            mv.run();
            auto u = db_.prepare("SELECT uuid FROM image WHERE id = ?");
            u.bind(1, k.id);
            u.step();
            if (moved_list.size() < 50) moved_list.push_back({{"image", u.text(0)}, {"to", f}});
            vanished.erase(v);
            ++moved;
        }
        // A missing file can still be cleared from Trash by its stored identity.
        for (auto& [key, ids] : vanished)
            for (size_t i : ids) if (!known[i].trashed) { rm.bind(1, known[i].id); rm.run(); ++removed; }
        t.commit();
    }

    // 3. The rest is new, added where it is.
    int64_t added = 0;
    if (!to_add.empty()) {
        Json items = Json::array();
        for (auto& f : to_add) items.push_back(f);
        Json a = add_images({{"items", items}, {"mode", "reference"}, {"recent_import", recent_import}}, true);
        added = a["added"].get<int64_t>();
        if (a.contains("recent_import")) report["recent_import"] = a["recent_import"];
    }
    report["seen"] = files.size();
    report["added"] = added;
    report["moved"] = moved;
    report["moved_files"] = moved_list;
    report["removed"] = removed;
    report["restored"] = restored;
    report["updated"] = updated;
    report["unchanged"] = unchanged;
    report["ms"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return report;
}

Json Library::sync_watched(int64_t watched_id, bool first) {
    auto s = db_.prepare("SELECT uuid, location_id, recursive, skip FROM watched_folder WHERE id = ?");
    s.bind(1, watched_id);
    if (!s.step()) throw ApiError("not_found", "no watched folder");
    std::string uuid = s.text(0);
    std::string root = resolve_location(s.i64(1));
    bool recursive = s.i64(2) != 0;
    std::set<std::string> skip;
    if (!s.is_null(3)) for (auto& k : Json::parse(s.text(3))) skip.insert(k.get<std::string>());
    Json report = sync_tree(root, recursive, skip, first);
    report["folder"] = uuid;
    if (!report.value("offline", false)) {
        auto u = db_.prepare("UPDATE watched_folder SET synced_at = ?, last_report = ? WHERE id = ?");
        u.bind(1, now_unix()).bind(2, report.dump()).bind(3, watched_id);
        u.run();
    }
    return report;
}

Json Library::folders_add(const Json& params) {
    require_own_library();
    std::string path = fs::path(need_string(params, "path")).lexically_normal().string();
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    std::error_code ec;
    if (!fs::is_directory(path, ec)) throw ApiError("not_found", "no folder at " + path);
    // A Capture One catalog is linked (capture_one.link), never walked as a
    // folder: its Originals are Capture One's.
    for (fs::path a(path); ; a = a.parent_path()) {
        if (is_library_package(a)) throw ApiError("invalid_params", "the folder is inside another library: " + a.string());
        if (!a.has_parent_path() || a.parent_path() == a) break;
    }
    if (path == path_ || is_prefix_dir(path_, path))
        throw ApiError("invalid_params", "the folder is inside this library; it is already its own");
    bool recursive = params.value("recursive", true);
    auto skip = string_list(params, "skip");
    int64_t loc = ensure_location(path);
    int64_t id;
    bool first = true;
    {
        auto s = db_.prepare("SELECT id FROM watched_folder WHERE location_id = ?");
        s.bind(1, loc);
        if (s.step()) {
            id = s.i64(0);
            first = false;
        } else {
            Json sk = Json::array();
            for (auto& k : skip) sk.push_back(k);
            auto ins = db_.prepare("INSERT INTO watched_folder(uuid, location_id, recursive, skip, added_at) VALUES (?, ?, ?, ?, ?)");
            ins.bind(1, new_uuid()).bind(2, loc).bind(3, int64_t(recursive)).bind(4, sk.dump()).bind(5, now_unix());
            ins.run();
            id = db_.last_insert_id();
        }
    }
    int64_t col = ensure_folder(loc);
    Json report = sync_watched(id, first);
    auto c = db_.prepare("SELECT uuid FROM collection WHERE id = ?");
    c.bind(1, col);
    c.step();
    return {{"folder", report["folder"]}, {"collection", c.text(0)}, {"path", path}, {"sync", report}};
}

Json Library::folders_list(const Json&) {
    if (!locations_) build_location_cache();
    Json out = Json::array();
    auto s = db_.prepare("SELECT w.uuid, w.location_id, w.recursive, w.skip, w.added_at, w.synced_at, w.last_report,"
                         " (SELECT uuid FROM collection WHERE kind = 'folder' AND origin = 'local' AND folder_location_id = w.location_id)"
                         " FROM watched_folder w ORDER BY w.id");
    while (s.step()) {
        std::string dir = resolve_location(s.i64(1));
        bool recursive = s.i64(2) != 0;
        std::string in;
        for (auto id : locations_under(dir, recursive)) in += (in.empty() ? "" : ",") + std::to_string(id);
        int64_t n = 0;
        if (!in.empty()) {
            auto c = db_.prepare("SELECT count(*) FROM image WHERE origin_state = 'present' AND location_id IN (" + in + ")");
            c.step();
            n = c.i64(0);
        }
        std::error_code ec;
        Json j{{"folder", s.text(0)}, {"path", dir}, {"recursive", recursive},
               {"skip", s.is_null(3) ? Json::array() : Json::parse(s.text(3))}, {"collection", opt(s.opt_text(7))},
               {"online", fs::is_directory(dir, ec)}, {"image_count", n}, {"added_at", iso(s.f64(4), true)},
               {"synced_at", s.is_null(5) ? Json(nullptr) : Json(iso(s.f64(5), true))},
               {"last_sync", s.is_null(6) ? Json(nullptr) : Json::parse(s.text(6))}};
        if (j["last_sync"].is_object()) j["last_sync"].erase("moved_files");
        out.push_back(std::move(j));
    }
    return {{"folders", out}};
}

Json Library::folders_sync(const Json& params) {
    require_own_library();
    std::vector<int64_t> ids;
    if (params.contains("folder") && params["folder"].is_string()) {
        auto s = db_.prepare("SELECT id FROM watched_folder WHERE uuid = ?");
        s.bind(1, params["folder"].get<std::string>());
        if (!s.step()) throw ApiError("not_found", "no watched folder " + params["folder"].get<std::string>());
        ids.push_back(s.i64(0));
    } else {
        auto s = db_.prepare("SELECT id FROM watched_folder ORDER BY id");
        while (s.step()) ids.push_back(s.i64(0));
    }
    Json out;
    Json folders = Json::array();
    int64_t added = 0, moved = 0, removed = 0, restored = 0;
    auto sum = [&](const Json& r) {
        added += r.value("added", int64_t{0});
        moved += r.value("moved", int64_t{0});
        removed += r.value("removed", int64_t{0});
        restored += r.value("restored", int64_t{0});
    };
    for (int64_t id : ids) {
        Json r = sync_watched(id, false);
        sum(r);
        folders.push_back(std::move(r));
    }
    out["folders"] = folders;
    // A session is a folder kept in step too: its own tree, whatever
    // Finder, a card copy or a tethered camera put there.
    if (kind_ == "session" && !(params.contains("folder") && params["folder"].is_string())) {
        Json r = sync_tree(path_, true, {}, false);
        sum(r);
        out["session"] = r;
    }
    out["added"] = added;
    out["moved"] = moved;
    out["removed"] = removed;
    out["restored"] = restored;
    return out;
}

Json Library::folders_remove(const Json& params) {
    std::string uuid = need_string(params, "folder");
    auto s = db_.prepare("DELETE FROM watched_folder WHERE uuid = ?");
    s.bind(1, uuid);
    s.run();
    if (db_.changes() == 0) throw ApiError("not_found", "no watched folder " + uuid);
    // Its images stay, as referenced images no sync looks after any more.
    return {{"removed", true}, {"images_removed", 0}};
}


// --- a copy of a Capture One catalog, and its updates -------------------------------------------
//
// `capture_one.copy` makes an ordinary SpektraLab catalog (origin `none`, every row `local`) out of
// a Capture One catalog. `capture_one.update` later brings in what Capture One changed, and
// SpektraLab wins: for each copied row `copy_source` holds the values Capture One had at the copy
// or the last update (the baseline), and a value Capture One changed is applied only where the
// copy still holds the baseline. Either way the baseline becomes Capture One's new value, so the
// next update compares against it. Nothing is deleted because Capture One deleted it: the row is
// marked `origin_state = 'removed'` and comes back if Capture One's does. Rows SpektraLab added
// have no `copy_source` entry and are never touched; a copied row SpektraLab deleted keeps its
// entry and is not brought back. docs/DESIGN.md, "Copies".

namespace {

struct SourceRead {
    c1::Located loc;
    c1::Snapshot snap;
    c1::Catalog cat;
    double ms = 0;
};

/// The catalog through the same verified snapshot `capture_one.link` reads, deleted before this
/// returns. `source_busy` while Capture One has a hot journal.
SourceRead read_source(const std::string& source) {
    SourceRead r;
    try {
        r.loc = c1::locate(source);
    } catch (const std::exception& e) {
        throw ApiError("not_found", std::string("the Capture One catalog is not reachable: ") + e.what());
    }
    if (fs::path(r.loc.database).extension() == ".cosessiondb")
        throw ApiError("unsupported", "copying a Capture One session waits for its schema to be verified (SESSION-DESIGN.md §6)");
    auto t0 = std::chrono::steady_clock::now();
    std::string scratch = (fs::temp_directory_path() / ("spklib-snapshot-" + new_uuid())).string();
    std::error_code ec;
    try {
        r.snap = c1::take_snapshot(r.loc.database, scratch);
    } catch (const c1::SourceBusy& e) {
        fs::remove_all(scratch, ec);
        throw ApiError("source_busy", e.what());
    } catch (const std::exception& e) {
        fs::remove_all(scratch, ec);
        throw ApiError("io", std::string("the catalog could not be copied: ") + e.what());
    }
    try {
        r.cat = c1::read(r.snap.path);
    } catch (const std::exception& e) {
        fs::remove_all(scratch, ec);
        throw ApiError("unsupported", e.what());
    }
    fs::remove_all(scratch, ec);
    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return r;
}

Json column_json(const Stmt& s, int col) {
    switch (s.type(col)) {
    case SQLITE_NULL: return nullptr;
    case SQLITE_INTEGER: return s.i64(col);
    case SQLITE_FLOAT: return s.f64(col);
    default: return s.text(col);
    }
}

Json val_json(const Val& x) {
    return std::visit([](auto&& a) -> Json {
        using T = std::decay_t<decltype(a)>;
        if constexpr (std::is_same_v<T, std::monostate>) return nullptr;
        else return a;
    }, x);
}

void bind_json(Stmt& s, int i, const Json& j) {
    if (j.is_null()) s.bind(i, nullptr);
    else if (j.is_boolean()) s.bind(i, int64_t(j.get<bool>()));
    else if (j.is_number_integer()) s.bind(i, j.get<int64_t>());
    else if (j.is_number()) s.bind(i, j.get<double>());
    else if (j.is_string()) s.bind(i, j.get<std::string>());
    else s.bind(i, j.dump());
}

struct CopyTally {
    int64_t added = 0, updated = 0, unchanged = 0, gone = 0, restored = 0, deleted_here = 0;
    Json to_json() const {
        return {{"added", added}, {"updated", updated}, {"unchanged", unchanged}, {"gone", gone},
                {"restored", restored}, {"deleted_in_spektralab", deleted_here}};
    }
};

/// What `copy_source` knows of one Capture One row.
struct Known {
    std::string row_uuid;
    Json base;
    bool removed = false;
};

/// `copy_source`, and the rows it names.
class CopyIndex {
public:
    explicit CopyIndex(Db& db)
        : db_(db), put_(db.prepare("INSERT INTO copy_source(tbl, key, row_uuid, base, removed) VALUES (?1, ?2, ?3, ?4, ?5)"
                                   " ON CONFLICT(tbl, key) DO UPDATE SET row_uuid = ?3, base = ?4, removed = ?5")) {}

    std::map<std::string, Known> load(const char* tbl) {
        std::map<std::string, Known> m;
        auto s = db_.prepare("SELECT key, row_uuid, base, removed FROM copy_source WHERE tbl = ?");
        s.bind(1, tbl);
        while (s.step()) m[s.text(0)] = {s.text(1), Json::parse(s.text(2)), s.i64(3) != 0};
        return m;
    }
    void put(const char* tbl, const std::string& key, const std::string& row_uuid, const Json& base, bool removed) {
        put_.bind(1, tbl).bind(2, key).bind(3, row_uuid).bind(4, base.dump()).bind(5, int64_t(removed));
        put_.run();
    }
    /// The row's id and origin_state, if SpektraLab still has it.
    std::optional<std::pair<int64_t, std::string>> row(const std::string& tbl, const std::string& uuid) {
        auto it = find_.find(tbl);
        if (it == find_.end())
            it = find_.emplace(tbl, db_.prepare("SELECT id, origin_state FROM " + tbl + " WHERE uuid = ?")).first;
        Stmt& s = it->second;
        s.bind(1, uuid);
        std::optional<std::pair<int64_t, std::string>> out;
        if (s.step()) out = std::pair(s.i64(0), s.text(1));
        s.reset();
        return out;
    }
    bool uuid_taken(const std::string& tbl, const std::string& uuid) { return row(tbl, uuid).has_value(); }
    void set_state(const std::string& tbl, int64_t id, const char* state) {
        auto s = db_.prepare("UPDATE " + tbl + " SET origin_state = ? WHERE id = ?");
        s.bind(1, state).bind(2, id);
        s.run();
    }
    /// One column of a row, from a value of the baseline's kind. Column names come from this file.
    void set_column(const std::string& tbl, const std::string& col, int64_t id, const Json& v) {
        std::string key = tbl + "." + col;
        auto it = set_.find(key);
        if (it == set_.end()) it = set_.emplace(key, db_.prepare("UPDATE " + tbl + " SET " + col + " = ? WHERE id = ?")).first;
        bind_json(it->second, 1, v);
        it->second.bind(2, id);
        it->second.run();
    }

private:
    Db& db_;
    Stmt put_;
    std::map<std::string, Stmt> find_, set_;
};

const std::set<std::string> kFixedKinds = {"root", "all_images", "recent_imports", "trash", "in_library"};

const std::vector<std::string> kImageCols = {
    "file_name", "display_name", "kind", "inside_library", "width", "height", "file_size", "captured_local",
    "imported_at", "camera_make", "camera_model", "lens", "iso", "aperture", "shutter", "focal_length",
    "exposure_comp", "gps_lat", "gps_lon", "gps_alt"};

std::vector<Val> image_vals(const c1::Image& im) {
    return {v(im.file_name), v(im.display_name), v(im.kind), v(im.inside_catalog), v(im.width), v(im.height),
            v(im.file_size), v(im.captured_local), v(im.imported_at), v(im.camera_make), v(im.camera_model),
            v(im.lens), v(im.iso), v(im.aperture), v(im.shutter), v(im.focal_length), v(im.exposure_comp),
            v(im.gps_lat), v(im.gps_lon), v(im.gps_alt)};
}

Json sorted_keywords(const c1::Variant& va) {
    std::vector<std::string> k;
    if (va.meta.contains("keywords") && va.meta["keywords"].is_string()) k = split_keywords(va.meta["keywords"].get<std::string>());
    std::sort(k.begin(), k.end());
    k.erase(std::unique(k.begin(), k.end()), k.end());
    Json out = Json::array();
    for (auto& s : k) out.push_back(s);
    return out;
}

std::string local_key(int64_t id) { return "local:" + std::to_string(id); }

}  // namespace

Json Library::merge_capture_one(const c1::Catalog& cat, const std::string& package, Library* mirror) {
    const double now = now_unix();
    std::vector<std::string> warnings = cat.warnings;
    int64_t conflicts = 0;
    Json conflict_list = Json::array();
    CopyIndex idx(db_);

    // The rule, field by field. A field the baseline does not hold (one a later version tracks)
    // is adopted, never written over.
    auto merge = [&](const char* tbl, const std::string& row, const Json& base, const Json& theirs, const Json& ours) {
        Json apply = Json::object();
        for (auto& [k, val] : theirs.items()) {
            if (!base.contains(k) || base[k] == val) continue;  // Capture One did not change it
            const Json mine = ours.contains(k) ? ours[k] : Json();
            if (mine == val) continue;                           // both made the same change
            if (mine == base[k]) { apply[k] = val; continue; }   // only Capture One changed it
            ++conflicts;                                         // both changed it: SpektraLab's stays
            if (conflict_list.size() < 50)
                conflict_list.push_back({{"table", tbl}, {"row", row}, {"field", k}, {"spektralab", mine},
                                         {"capture_one", val}, {"baseline", base[k]}});
        }
        return apply;
    };
    // Rows Capture One no longer has: marked, never deleted.
    auto mark_gone = [&](const char* tbl, const std::map<std::string, Known>& known, const std::set<std::string>& seen,
                         CopyTally& t, const std::function<bool(int64_t)>& keep = {}) {
        for (auto& [key, k] : known) {
            if (seen.count(key) || k.removed) continue;
            auto row = idx.row(tbl, k.row_uuid);
            if (!row || row->second != "present") continue;
            if (keep && keep(row->first)) continue;
            idx.set_state(tbl, row->first, "removed");
            idx.put(tbl, key, k.row_uuid, k.base, true);
            ++t.gone;
        }
    };
    // Key <-> row id, for every copied row that still exists.
    auto ids_of = [&](const char* tbl, std::unordered_map<std::string, int64_t>& id, std::unordered_map<int64_t, std::string>& key) {
        auto s = db_.prepare(std::string("SELECT cs.key, t.id FROM copy_source cs JOIN ") + tbl +
                             " t ON t.uuid = cs.row_uuid WHERE cs.tbl = ?");
        s.bind(1, tbl);
        while (s.step()) { id[s.text(0)] = s.i64(1); key[s.i64(1)] = s.text(0); }
    };

    // SpektraLab's own data on a mirror of the same catalog: overrides and edits, by Capture One's key.
    struct Over { std::optional<int64_t> rating, color_tag, revision; std::optional<std::string> edit; double edited = 0; };
    std::unordered_map<std::string, Over> over_v;
    std::unordered_map<std::string, int64_t> over_trashed;
    int64_t from_ratings = 0, from_tags = 0, from_trashed = 0, from_edits = 0;
    if (mirror) {
        auto s = mirror->db_.prepare("SELECT v.origin_key, v.rating, v.color_tag, e.json, e.revision, e.modified_at FROM variant v"
                                     " LEFT JOIN edit e ON e.variant_id = v.id WHERE v.origin = 'capture_one'"
                                     " AND (v.rating IS NOT NULL OR v.color_tag IS NOT NULL OR e.variant_id IS NOT NULL)");
        while (s.step()) over_v[s.text(0)] = {s.opt_i64(1), s.opt_i64(2), s.opt_i64(4), s.opt_text(3), s.opt_f64(5).value_or(0)};
        auto t = mirror->db_.prepare("SELECT origin_key, trashed FROM image WHERE origin = 'capture_one' AND trashed IS NOT NULL");
        while (t.step()) over_trashed[t.text(0)] = t.i64(1);
    }

    Json report;

    // --- locations ------------------------------------------------------------------------------
    // Resolved as a mirror resolves them: absolute folders as Capture One names them, in-catalog
    // ones (`base = 'origin'`) inside the package, which `copied_from.path` names.
    std::unordered_map<std::string, int64_t> loc_id;
    std::unordered_map<int64_t, std::string> loc_key;
    ids_of("path_location", loc_id, loc_key);
    {
        CopyTally t;
        auto known = idx.load("path_location");
        std::set<std::string> seen;
        auto ins = db_.prepare("INSERT INTO path_location(uuid, base, root, path, volume) VALUES (?, ?, ?, ?, ?)");
        auto cur = db_.prepare("SELECT base, root, path, volume FROM path_location WHERE id = ?");
        for (auto& l : cat.locations) {
            const std::string key = std::to_string(l.pk);
            seen.insert(key);
            Json theirs = {{"base", l.relative ? "origin" : "absolute"}, {"root", l.mac_root}, {"path", l.relative_path},
                           {"volume", l.volume}};
            auto k = known.find(key);
            if (k == known.end()) {
                std::string u = new_uuid();
                ins.bind(1, u).bind(2, theirs["base"].get<std::string>()).bind(3, l.mac_root).bind(4, l.relative_path).bind(5, l.volume);
                ins.run();
                loc_id[key] = db_.last_insert_id();
                loc_key[db_.last_insert_id()] = key;
                idx.put("path_location", key, u, theirs, false);
                ++t.added;
                continue;
            }
            auto row = idx.row("path_location", k->second.row_uuid);
            if (!row) { ++t.deleted_here; idx.put("path_location", key, k->second.row_uuid, theirs, k->second.removed); continue; }
            bool back = false;
            if (k->second.removed) { idx.set_state("path_location", row->first, "present"); ++t.restored; back = true; }
            cur.bind(1, row->first);
            cur.step();
            Json ours = {{"base", column_json(cur, 0)}, {"root", column_json(cur, 1)}, {"path", column_json(cur, 2)}, {"volume", column_json(cur, 3)}};
            cur.reset();
            Json apply = merge("path_location", k->second.row_uuid, k->second.base, theirs, ours);
            for (auto& [c, val] : apply.items()) idx.set_column("path_location", c, row->first, val);
            if (!apply.empty()) ++t.updated;
            else if (!back) ++t.unchanged;
            idx.put("path_location", key, k->second.row_uuid, theirs, false);
        }
        mark_gone("path_location", known, seen, t);
        report["locations"] = t.to_json();
    }
    auto loc_key_of = [&](std::optional<int64_t> id) -> Json {
        if (!id) return nullptr;
        auto it = loc_key.find(*id);
        return it == loc_key.end() ? Json(local_key(*id)) : Json(it->second);
    };

    // --- images ---------------------------------------------------------------------------------
    std::unordered_map<int64_t, std::string> c1_location_key;
    for (auto& l : cat.locations) c1_location_key[l.pk] = std::to_string(l.pk);
    std::unordered_map<int64_t, std::string> image_uuid;  // Capture One's pk -> its key
    std::set<std::string> c1_images;
    for (auto& im : cat.images) { image_uuid[im.pk] = im.uuid; c1_images.insert(im.uuid); }
    std::unordered_map<std::string, int64_t> img_id;
    std::unordered_map<int64_t, std::string> img_key;
    ids_of("image", img_id, img_key);
    {
        CopyTally t;
        auto known = idx.load("image");
        std::set<std::string> seen;
        std::string cols, qs;
        for (auto& c : kImageCols) { cols += ", " + c; qs += ", ?"; }
        auto ins = db_.prepare("INSERT INTO image(uuid, location_id" + cols + ", origin_trashed, trashed, added_at, described_at)"
                               " VALUES (?, ?" + qs + ", 0, ?, ?, ?)");
        auto cur = db_.prepare("SELECT location_id, COALESCE(trashed, origin_trashed)" + cols + " FROM image WHERE id = ?");
        for (auto& im : cat.images) {
            const std::string& key = im.uuid;
            auto l = loc_id.find(c1_location_key.count(im.location) ? c1_location_key[im.location] : std::string());
            if (l == loc_id.end()) {
                warnings.push_back("image " + im.uuid + " (" + im.file_name + ") has no location; skipped");
                continue;
            }
            seen.insert(key);
            const std::vector<Val> vals = image_vals(im);
            Json theirs = {{"location", c1_location_key[im.location]}};
            for (size_t i = 0; i < kImageCols.size(); ++i) theirs[kImageCols[i]] = val_json(vals[i]);
            theirs["trashed"] = int64_t(im.trashed);
            auto k = known.find(key);
            if (k == known.end()) {
                std::string u = idx.uuid_taken("image", im.uuid) ? new_uuid() : im.uuid;
                int64_t trashed = im.trashed;
                if (auto o = over_trashed.find(key); o != over_trashed.end()) { trashed = o->second; ++from_trashed; }
                ins.bind(1, u).bind(2, l->second);
                for (size_t i = 0; i < vals.size(); ++i) bind_val(ins, 3 + int(i), vals[i]);
                const int n = 3 + int(vals.size());
                ins.bind(n, trashed).bind(n + 1, im.imported_at.value_or(now)).bind(n + 2, now);
                ins.run();
                img_id[key] = db_.last_insert_id();
                img_key[db_.last_insert_id()] = key;
                idx.put("image", key, u, theirs, false);
                ++t.added;
                continue;
            }
            auto row = idx.row("image", k->second.row_uuid);
            if (!row) { ++t.deleted_here; idx.put("image", key, k->second.row_uuid, theirs, k->second.removed); continue; }
            bool back = false;
            if (k->second.removed) { idx.set_state("image", row->first, "present"); ++t.restored; back = true; }
            cur.bind(1, row->first);
            cur.step();
            Json ours = {{"location", loc_key_of(cur.opt_i64(0))}};
            for (size_t i = 0; i < kImageCols.size(); ++i) ours[kImageCols[i]] = column_json(cur, 2 + int(i));
            ours["trashed"] = column_json(cur, 1);
            cur.reset();
            Json apply = merge("image", k->second.row_uuid, k->second.base, theirs, ours);
            for (auto& [c, val] : apply.items()) {
                if (c == "location") {
                    if (loc_id.count(val.get<std::string>())) idx.set_column("image", "location_id", row->first, loc_id[val.get<std::string>()]);
                } else {
                    idx.set_column("image", c, row->first, val);
                }
            }
            if (!apply.empty()) ++t.updated;
            else if (!back) ++t.unchanged;
            idx.put("image", key, k->second.row_uuid, theirs, false);
        }
        mark_gone("image", known, seen, t);
        report["images"] = t.to_json();
    }

    // --- variants -------------------------------------------------------------------------------
    {
        CopyTally t;
        auto known = idx.load("variant");
        std::set<std::string> seen;
        auto ins = db_.prepare("INSERT INTO variant(uuid, image_id, position, origin_meta, origin_geometry, origin_modified,"
                               " rating, color_tag, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");
        auto taken = db_.prepare("SELECT 1 FROM variant WHERE image_id = ? AND position = ?");
        auto next = db_.prepare("SELECT COALESCE(MAX(position), 0) + 1 FROM variant WHERE image_id = ?");
        auto cur = db_.prepare("SELECT position, COALESCE(rating, origin_rating, 0), NULLIF(COALESCE(color_tag, origin_color_tag, 0), 0),"
                               " origin_meta, origin_geometry, origin_modified FROM variant WHERE id = ?");
        auto kw_cur = db_.prepare("SELECT keyword FROM variant_keyword WHERE variant_id = ? ORDER BY keyword");
        auto kw_del = db_.prepare("DELETE FROM variant_keyword WHERE variant_id = ?");
        auto kw_ins = db_.prepare("INSERT OR IGNORE INTO variant_keyword(variant_id, keyword, origin) VALUES (?, ?, 'local')");
        auto info_upd = db_.prepare("UPDATE variant SET origin_meta = ?, origin_geometry = ?, origin_modified = ? WHERE id = ?");
        auto edit_ins = db_.prepare("INSERT OR IGNORE INTO edit(variant_id, json, revision, modified_at) VALUES (?, ?, ?, ?)");
        auto set_keywords = [&](int64_t id, const Json& kws) {
            kw_del.bind(1, id);
            kw_del.run();
            for (auto& k : kws) { kw_ins.bind(1, id).bind(2, k.get<std::string>()); kw_ins.run(); }
        };
        for (auto& va : cat.variants) {
            const std::string& key = va.uuid;
            auto ik = image_uuid.find(va.image);
            if (ik == image_uuid.end()) continue;
            auto im = img_id.find(ik->second);
            if (im == img_id.end()) continue;  // its image was skipped, or SpektraLab no longer has it
            seen.insert(key);
            Json theirs = {{"position", va.position}, {"rating", va.rating.value_or(0)},
                           {"color_tag", va.color_tag && *va.color_tag ? Json(*va.color_tag) : Json(nullptr)},
                           {"keywords", sorted_keywords(va)}};
            const Val meta = va.meta.empty() ? Val() : Val(va.meta.dump());
            const Val geom = va.geometry.empty() ? Val() : Val(va.geometry.dump());
            auto k = known.find(key);
            if (k == known.end()) {
                std::string u = idx.uuid_taken("variant", va.uuid) ? new_uuid() : va.uuid;
                int64_t pos = va.position;
                taken.bind(1, im->second).bind(2, pos);
                if (taken.step()) { next.bind(1, im->second); next.step(); pos = next.i64(0); next.reset(); }
                taken.reset();
                std::optional<int64_t> rating = va.rating, color = va.color_tag;
                const Over* o = nullptr;
                if (auto it = over_v.find(key); it != over_v.end()) o = &it->second;
                if (o && o->rating) { rating = o->rating; ++from_ratings; }
                if (o && o->color_tag) { color = o->color_tag; ++from_tags; }
                ins.bind(1, u).bind(2, im->second).bind(3, pos);
                bind_val(ins, 4, meta);
                bind_val(ins, 5, geom);
                ins.bind(6, int64_t(va.modified)).bind(7, rating).bind(8, color).bind(9, now);
                ins.run();
                const int64_t vid = db_.last_insert_id();
                set_keywords(vid, theirs["keywords"]);
                if (o && o->edit) {
                    edit_ins.bind(1, vid).bind(2, *o->edit).bind(3, o->revision.value_or(1)).bind(4, o->edited);
                    edit_ins.run();
                    ++from_edits;
                }
                idx.put("variant", key, u, theirs, false);
                ++t.added;
                continue;
            }
            auto row = idx.row("variant", k->second.row_uuid);
            if (!row) { ++t.deleted_here; idx.put("variant", key, k->second.row_uuid, theirs, k->second.removed); continue; }
            bool back = false;
            if (k->second.removed) { idx.set_state("variant", row->first, "present"); ++t.restored; back = true; }
            cur.bind(1, row->first);
            cur.step();
            Json ours = {{"position", column_json(cur, 0)}, {"rating", column_json(cur, 1)}, {"color_tag", column_json(cur, 2)}};
            bool info_changed = !(val_json(meta) == column_json(cur, 3) && val_json(geom) == column_json(cur, 4) &&
                                  column_json(cur, 5) == Json(int64_t(va.modified)));
            cur.reset();
            Json kws = Json::array();
            kw_cur.bind(1, row->first);
            while (kw_cur.step()) kws.push_back(kw_cur.text(0));
            kw_cur.reset();
            ours["keywords"] = kws;
            Json apply = merge("variant", k->second.row_uuid, k->second.base, theirs, ours);
            for (auto& [c, val] : apply.items()) {
                if (c == "keywords") set_keywords(row->first, val);
                else idx.set_column("variant", c, row->first, val);
            }
            // Capture One's own description of the variant (IPTC text, geometry, "adjusted") is
            // nobody else's: it follows Capture One.
            if (info_changed) {
                bind_val(info_upd, 1, meta);
                bind_val(info_upd, 2, geom);
                info_upd.bind(3, int64_t(va.modified)).bind(4, row->first);
                info_upd.run();
            }
            if (!apply.empty() || info_changed) ++t.updated;
            else if (!back) ++t.unchanged;
            idx.put("variant", key, k->second.row_uuid, theirs, false);
        }
        mark_gone("variant", known, seen, t);
        report["variants"] = t.to_json();
    }

    // --- collections ----------------------------------------------------------------------------
    // Capture One's fixed rows (root, All Images, Recent Imports, Trash, In Catalog) are the copy's
    // own fixed rows. A collection under Capture One's root is top level in the copy (parent null,
    // as SpektraLab's own albums are); Recent Captures, which SpektraLab does not make, is a row of
    // that kind under the copy's root. Dangling folder parents are repaired as a sync repairs them.
    std::map<int64_t, const c1::Collection*> col_by_pk;
    for (auto& co : cat.collections) col_by_pk[co.pk] = &co;
    int64_t repaired = 0;
    std::map<int64_t, std::optional<int64_t>> parent_of;
    {
        std::map<int64_t, std::string> dir;
        for (auto& l : cat.locations) dir[l.pk] = c1::resolve(l, package);
        std::vector<std::pair<std::string, int64_t>> folder_dirs;
        for (auto& co : cat.collections)
            if (co.kind == "folder" && co.folder_location && dir.count(*co.folder_location))
                folder_dirs.emplace_back(dir[*co.folder_location], co.pk);
        for (auto& co : cat.collections) {
            std::optional<int64_t> parent;
            if (co.parent && col_by_pk.count(*co.parent)) {
                parent = co.parent;
            } else if (co.parent) {
                if (co.kind == "folder" && co.folder_location && dir.count(*co.folder_location)) {
                    const std::string& mine = dir[*co.folder_location];
                    size_t best = 0;
                    for (auto& [d, pk] : folder_dirs)
                        if (pk != co.pk && is_prefix_dir(d, mine) && d.size() >= best) { best = d.size(); parent = pk; }
                } else if (cat.root_collection && col_by_pk.count(cat.root_collection)) {
                    parent = cat.root_collection;
                }
                ++repaired;
            }
            parent_of[co.pk] = parent;
        }
    }
    auto role_of = [&](const c1::Collection& co) {
        if (co.pk == cat.root_collection) return std::string("root");
        if (co.pk == cat.recent_imports_collection) return std::string("recent_imports");
        if (co.pk == cat.recent_captures_collection) return std::string("recent_captures");
        return co.kind;
    };
    std::unordered_map<std::string, int64_t> col_id;
    std::unordered_map<int64_t, std::string> col_key;
    ids_of("collection", col_id, col_key);
    std::set<std::string> c1_collections;
    int64_t mapped = 0;
    {
        CopyTally tc, tf;
        auto known = idx.load("collection");
        std::set<std::string> seen;
        std::optional<int64_t> local_root;
        {
            auto r = db_.prepare("SELECT id FROM collection WHERE kind = 'root' AND origin = 'local' ORDER BY id LIMIT 1");
            if (r.step()) local_root = r.i64(0);
        }
        std::set<int64_t> fixed_taken;
        for (auto& [k, id] : col_id) fixed_taken.insert(id);
        auto theirs_of = [&](const c1::Collection& co) {
            const std::string kind = role_of(co);
            Json j = {{"kind", kind}, {"name", co.name}, {"position", opt(co.position)},
                      {"criteria", opt(co.smart_criteria)},
                      {"criteria_format", co.smart_criteria ? Json("capture_one") : Json(nullptr)}};
            if (kind != "recent_captures") {
                auto p = parent_of[co.pk];
                j["parent"] = !p || *p == cat.root_collection ? Json(nullptr) : Json(col_by_pk[*p]->uuid);
            }
            j["folder_location"] = co.folder_location && c1_location_key.count(*co.folder_location)
                                       ? Json(c1_location_key[*co.folder_location]) : Json(nullptr);
            return j;
        };
        auto ins = db_.prepare("INSERT INTO collection(uuid, parent_id, kind, name, position, folder_location_id, criteria,"
                               " criteria_format, origin_entity, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        auto cur = db_.prepare("SELECT kind, name, position, criteria, criteria_format, parent_id, folder_location_id FROM collection WHERE id = ?");
        auto entity = db_.prepare("UPDATE collection SET origin_entity = ? WHERE id = ? AND origin_entity IS NOT ?1");
        auto fixed_row = db_.prepare("SELECT id, uuid FROM collection WHERE kind = ? AND origin = 'local' ORDER BY id");
        // Pass 1: every collection Capture One has gets its row, so that pass 2 can name parents.
        std::set<std::string> fresh, skip;
        for (auto& co : cat.collections) {
            const std::string& key = co.uuid;
            seen.insert(key);
            c1_collections.insert(key);
            const std::string kind = role_of(co);
            auto k = known.find(key);
            if (k != known.end()) {
                auto row = idx.row("collection", k->second.row_uuid);
                if (!row) {
                    ++(kind == "folder" ? tf : tc).deleted_here;
                    idx.put("collection", key, k->second.row_uuid, theirs_of(co), k->second.removed);
                    skip.insert(key);
                    continue;
                }
                if (k->second.removed) { idx.set_state("collection", row->first, "present"); ++(kind == "folder" ? tf : tc).restored; }
                continue;
            }
            fresh.insert(key);
            if (kFixedKinds.count(kind)) {
                fixed_row.bind(1, kind);
                std::optional<std::pair<int64_t, std::string>> found;
                while (fixed_row.step())
                    if (!fixed_taken.count(fixed_row.i64(0))) { found = std::pair(fixed_row.i64(0), fixed_row.text(1)); break; }
                fixed_row.reset();
                if (found) {
                    fixed_taken.insert(found->first);
                    col_id[key] = found->first;
                    col_key[found->first] = key;
                    idx.put("collection", key, found->second, theirs_of(co), false);
                    ++mapped;
                    continue;
                }
            }
            std::string u = idx.uuid_taken("collection", co.uuid) ? new_uuid() : co.uuid;
            std::optional<int64_t> folder;
            if (co.folder_location && c1_location_key.count(*co.folder_location) && loc_id.count(c1_location_key[*co.folder_location]))
                folder = loc_id[c1_location_key[*co.folder_location]];
            ins.bind(1, u).bind(2, kind == "recent_captures" ? local_root : std::nullopt).bind(3, kind).bind(4, co.name)
                .bind(5, co.position).bind(6, folder).bind(7, co.smart_criteria)
                .bind(8, co.smart_criteria ? std::optional<std::string>("capture_one") : std::nullopt).bind(9, co.entity)
                .bind(10, co.created_at.value_or(now));
            ins.run();
            col_id[key] = db_.last_insert_id();
            col_key[db_.last_insert_id()] = key;
            idx.put("collection", key, u, theirs_of(co), false);
        }
        auto col_key_of = [&](std::optional<int64_t> id) -> Json {
            if (!id) return nullptr;
            auto it = col_key.find(*id);
            return it == col_key.end() ? Json(local_key(*id)) : Json(it->second);
        };
        auto set_parent = [&](int64_t id, const Json& key) {
            std::optional<int64_t> p;
            if (key.is_string() && col_id.count(key.get<std::string>())) p = col_id[key.get<std::string>()];
            idx.set_column("collection", "parent_id", id, p ? Json(*p) : Json(nullptr));
        };
        // Pass 2: parents for the new rows, the rule for the others.
        for (auto& co : cat.collections) {
            const std::string& key = co.uuid;
            if (skip.count(key)) continue;
            const std::string kind = role_of(co);
            CopyTally& t = kind == "folder" ? tf : tc;
            const Json theirs = theirs_of(co);
            const int64_t id = col_id[key];
            if (fresh.count(key)) {
                // A fixed row keeps its place under the copy's root.
                cur.bind(1, id);
                cur.step();
                const std::string row_kind = cur.text(0);
                cur.reset();
                if (!kFixedKinds.count(row_kind) && theirs.contains("parent")) set_parent(id, theirs["parent"]);
                ++t.added;
                continue;
            }
            auto& k = known[key];
            cur.bind(1, id);
            cur.step();
            const std::string row_kind = cur.text(0);
            Json ours = {{"kind", column_json(cur, 0)}, {"name", column_json(cur, 1)}, {"position", column_json(cur, 2)},
                         {"criteria", column_json(cur, 3)}, {"criteria_format", column_json(cur, 4)},
                         {"parent", col_key_of(cur.opt_i64(5))}, {"folder_location", loc_key_of(cur.opt_i64(6))}};
            cur.reset();
            Json apply = Json::object();
            if (!kFixedKinds.count(row_kind)) apply = merge("collection", k.row_uuid, k.base, theirs, ours);
            for (auto& [c, val] : apply.items()) {
                if (c == "parent") set_parent(id, val);
                else if (c == "folder_location") {
                    std::optional<int64_t> l;
                    if (val.is_string() && loc_id.count(val.get<std::string>())) l = loc_id[val.get<std::string>()];
                    idx.set_column("collection", "folder_location_id", id, l ? Json(*l) : Json(nullptr));
                } else {
                    idx.set_column("collection", c, id, val);
                }
            }
            if (!kFixedKinds.count(row_kind)) {
                entity.bind(1, co.entity).bind(2, id);
                entity.run();
            }
            if (!apply.empty()) ++t.updated;
            else if (!k.removed) ++t.unchanged;
            idx.put("collection", key, k.row_uuid, theirs, false);
        }
        // Gone: the fixed rows never are; folders and the others are counted apart.
        auto kind_of = [&](int64_t id) {
            auto s = db_.prepare("SELECT kind FROM collection WHERE id = ?");
            s.bind(1, id);
            return s.step() ? s.text(0) : std::string();
        };
        mark_gone("collection", known, seen, tf, [&](int64_t id) { return kind_of(id) != "folder"; });
        mark_gone("collection", known, seen, tc, [&](int64_t id) { return kFixedKinds.count(kind_of(id)) > 0; });
        Json cj = tc.to_json();
        cj["parents_repaired"] = repaired;
        cj["mapped_to_fixed_rows"] = mapped;
        report["collections"] = cj;
        report["folders"] = tf.to_json();
    }

    // --- keywords (Capture One's keyword list) ---------------------------------------------------
    {
        CopyTally t;
        auto known = idx.load("keyword");
        std::set<std::string> seen;
        std::unordered_map<std::string, int64_t> kw_id;
        std::unordered_map<int64_t, std::string> kw_key;
        ids_of("keyword", kw_id, kw_key);
        std::map<int64_t, std::string> key_of_pk;
        for (auto& k : cat.keywords) key_of_pk[k.pk] = std::to_string(k.pk);
        auto theirs_of = [&](const c1::Keyword& k) {
            return Json{{"name", k.name}, {"parent", k.parent && key_of_pk.count(*k.parent) ? Json(key_of_pk[*k.parent]) : Json(nullptr)}};
        };
        auto ins = db_.prepare("INSERT INTO keyword(uuid, name) VALUES (?, ?)");
        std::set<std::string> fresh;
        for (auto& kw : cat.keywords) {
            const std::string key = std::to_string(kw.pk);
            seen.insert(key);
            if (known.count(key)) continue;
            std::string u = new_uuid();
            ins.bind(1, u).bind(2, kw.name);
            ins.run();
            kw_id[key] = db_.last_insert_id();
            kw_key[db_.last_insert_id()] = key;
            idx.put("keyword", key, u, theirs_of(kw), false);
            fresh.insert(key);
        }
        auto cur = db_.prepare("SELECT name, parent_id FROM keyword WHERE id = ?");
        auto set_parent = [&](int64_t id, const Json& key) {
            std::optional<int64_t> p;
            if (key.is_string() && kw_id.count(key.get<std::string>())) p = kw_id[key.get<std::string>()];
            idx.set_column("keyword", "parent_id", id, p ? Json(*p) : Json(nullptr));
        };
        for (auto& kw : cat.keywords) {
            const std::string key = std::to_string(kw.pk);
            const Json theirs = theirs_of(kw);
            if (fresh.count(key)) { set_parent(kw_id[key], theirs["parent"]); ++t.added; continue; }
            auto& k = known[key];
            auto row = idx.row("keyword", k.row_uuid);
            if (!row) { ++t.deleted_here; idx.put("keyword", key, k.row_uuid, theirs, k.removed); continue; }
            bool back = false;
            if (k.removed) { idx.set_state("keyword", row->first, "present"); ++t.restored; back = true; }
            cur.bind(1, row->first);
            cur.step();
            std::optional<int64_t> pid = cur.opt_i64(1);
            Json ours = {{"name", column_json(cur, 0)},
                         {"parent", !pid ? Json(nullptr) : kw_key.count(*pid) ? Json(kw_key[*pid]) : Json(local_key(*pid))}};
            cur.reset();
            Json apply = merge("keyword", k.row_uuid, k.base, theirs, ours);
            for (auto& [c, val] : apply.items()) {
                if (c == "parent") set_parent(row->first, val);
                else idx.set_column("keyword", c, row->first, val);
            }
            if (!apply.empty()) ++t.updated;
            else if (!back) ++t.unchanged;
            idx.put("keyword", key, k.row_uuid, theirs, false);
        }
        mark_gone("keyword", known, seen, t);
        report["keywords"] = t.to_json();
    }

    // --- album membership ------------------------------------------------------------------------
    // Capture One's additions are added. A membership Capture One removed is removed only where the
    // copy's album still holds exactly what Capture One's held at the baseline; once SpektraLab has
    // changed an album's membership, Capture One's removals from it are not applied. Memberships of
    // an album or image Capture One deleted are kept (the rows are only marked), and so is their
    // baseline, so that a row that comes back is compared against what it had.
    {
        using Pair = std::pair<std::string, std::string>;
        std::set<Pair> theirs, base;
        for (auto& [c, i] : cat.album_members) {
            auto ci = col_by_pk.find(c);
            auto ii = image_uuid.find(i);
            if (ci != col_by_pk.end() && ii != image_uuid.end()) theirs.insert({ci->second->uuid, ii->second});
        }
        {
            auto s = db_.prepare("SELECT album_key, image_key FROM copy_member");
            while (s.step()) base.insert({s.text(0), s.text(1)});
        }
        std::map<std::string, std::set<std::string>> theirs_by, base_by;
        for (auto& [a, i] : theirs) theirs_by[a].insert(i);
        for (auto& [a, i] : base) base_by[a].insert(i);
        std::set<std::string> albums;
        for (auto& [a, _] : theirs_by) albums.insert(a);
        for (auto& [a, _] : base_by) albums.insert(a);
        int64_t added = 0, removed = 0, kept = 0;
        auto members = db_.prepare("SELECT image_id FROM collection_image WHERE collection_id = ?");
        auto add = db_.prepare("INSERT OR IGNORE INTO collection_image(collection_id, image_id, position)"
                               " VALUES (?1, ?2, (SELECT COALESCE(MAX(position), 0) + 1 FROM collection_image WHERE collection_id = ?1))");
        auto del = db_.prepare("DELETE FROM collection_image WHERE collection_id = ? AND image_id = ?");
        for (auto& a : albums) {
            // An album SpektraLab deleted has no row: nothing to add to or remove from.
            auto ci = col_id.find(a);
            if (ci == col_id.end()) continue;
            std::set<std::string> ours;
            members.bind(1, ci->second);
            while (members.step()) {
                auto it = img_key.find(members.i64(0));
                ours.insert(it == img_key.end() ? local_key(members.i64(0)) : it->second);
            }
            members.reset();
            const std::set<std::string>& t_a = theirs_by[a];
            const std::set<std::string>& b_a = base_by[a];
            const bool untouched = ours == b_a;
            for (auto& i : t_a) {
                if (b_a.count(i)) continue;
                auto im = img_id.find(i);
                if (im == img_id.end()) continue;
                add.bind(1, ci->second).bind(2, im->second);
                add.run();
                added += db_.changes();
            }
            if (!c1_collections.count(a)) continue;  // the album is gone from Capture One: kept as it is
            for (auto& i : b_a) {
                if (t_a.count(i) || !c1_images.count(i) || !ours.count(i)) continue;
                if (untouched) {
                    del.bind(1, ci->second).bind(2, img_id[i]);
                    del.run();
                    removed += db_.changes();
                } else {
                    ++kept;
                    ++conflicts;
                    if (conflict_list.size() < 50)
                        conflict_list.push_back({{"table", "collection_image"}, {"row", a}, {"field", "member"},
                                                 {"spektralab", "kept"}, {"capture_one", "removed"}, {"image", i}});
                }
            }
        }
        db_.exec("DELETE FROM copy_member");
        auto put = db_.prepare("INSERT OR IGNORE INTO copy_member(album_key, image_key) VALUES (?, ?)");
        for (auto& [a, i] : theirs) { put.bind(1, a).bind(2, i); put.run(); }
        for (auto& [a, i] : base)
            if (!c1_collections.count(a) || !c1_images.count(i)) { put.bind(1, a).bind(2, i); put.run(); }
        report["members"] = {{"added", added}, {"removed", removed}, {"kept", kept}};
    }

    report["conflicts_kept"] = conflicts;
    report["conflicts"] = conflict_list;
    if (mirror)
        report["from_mirror"] = {{"ratings", from_ratings}, {"color_tags", from_tags}, {"trashed", from_trashed}, {"edits", from_edits}};
    report["warnings"] = warnings;
    return report;
}

std::unique_ptr<Library> Library::copy_capture_one(const std::string& source, const std::string& path_in, const Json& options,
                                                   Library* mirror, Json& report) {
    fs::path p = fs::absolute(fs::path(path_in)).lexically_normal();
    if (p.filename().empty()) p = p.parent_path();
    if (p.extension() != ".spkcatalog") p += ".spkcatalog";
    std::error_code ec;
    if (fs::exists(p, ec) || fs::is_symlink(p, ec)) throw ApiError("exists", "something is already at " + p.string());
    if (mirror && mirror->meta("origin_kind", "none") != "capture_one.catalog")
        throw ApiError("invalid_params", "'mirror' must be a library capture_one.link made");

    auto t0 = std::chrono::steady_clock::now();
    SourceRead src = read_source(source);
    if (mirror && mirror->meta("origin_document_uuid") != src.cat.document_uuid)
        throw ApiError("conflict", "the mirror links another catalog (document " + mirror->meta("origin_document_uuid") +
                                       ", this one is " + src.cat.document_uuid + ")");
    auto t_read = std::chrono::steady_clock::now();

    Json o = Json::object();
    o["name"] = options.is_object() && options.contains("name") && options["name"].is_string()
                    ? options["name"].get<std::string>() : fs::path(src.loc.package).stem().string();
    std::unique_ptr<Library> lib = create(p.string(), "catalog", o);
    try {
        Transaction t(lib->db_);
        const double now = now_unix();
        Json cf = {{"kind", "capture_one.catalog"}, {"path", src.loc.package}, {"database", src.loc.database},
                   {"document_uuid", src.cat.document_uuid}, {"format", src.cat.format},
                   {"fingerprint", src.snap.source.to_json()}, {"copied_at", now}, {"updated_at", nullptr}};
        lib->set_meta_value("copied_from", cf.dump());
        Json m = lib->merge_capture_one(src.cat, src.loc.package, mirror);
        report = Json::object();
        report["images"] = m["images"]["added"];
        report["variants"] = m["variants"]["added"];
        report["collections"] = m["collections"]["added"];
        report["folders"] = m["folders"]["added"];
        report["keywords"] = m["keywords"]["added"];
        report["album_members"] = m["members"]["added"];
        report["locations"] = m["locations"]["added"];
        report["mapped_to_fixed_rows"] = m["collections"]["mapped_to_fixed_rows"];
        report["parents_repaired"] = m["collections"]["parents_repaired"];
        if (m.contains("from_mirror")) report["from_mirror"] = m["from_mirror"];
        report["document_uuid"] = src.cat.document_uuid;
        report["format"] = src.cat.format;
        report["snapshot_attempts"] = src.snap.attempts;
        report["warnings"] = m["warnings"];
        auto t_end = std::chrono::steady_clock::now();
        report["ms"] = {{"snapshot_and_read", std::chrono::duration<double, std::milli>(t_read - t0).count()},
                        {"write", std::chrono::duration<double, std::milli>(t_end - t_read).count()}};
        auto log = lib->db_.prepare("INSERT INTO sync_log(at, report) VALUES (?, ?)");
        log.bind(1, now).bind(2, Json{{"copy", report}}.dump());
        log.run();
        t.commit();
    } catch (...) {
        // A copy that did not finish is not worth keeping.
        lib.reset();
        fs::remove_all(p, ec);
        throw;
    }
    lib->locations_.reset();
    return lib;
}

// An independent copy for culling owns both the records and the photos. The
// ordinary updatable Capture One copy deliberately retains its references.
std::unique_ptr<Library> Library::independent_copy(const std::string& source, const std::string& path,
                                                  const Json& params, Library* mirror, Json& report) {
    const std::string kind = need_string(params, "kind");
    if (kind != "session" && kind != "catalog") throw ApiError("invalid_params", "expected catalog or session");
    const bool session = kind == "session";
    if (source.find('\0') != std::string::npos || path.find('\0') != std::string::npos)
        throw ApiError("invalid_params", "invalid source or destination path");
    fs::path target = fs::absolute(path).lexically_normal();
    if (target.filename().empty()) target = target.parent_path();
    if (!session && target.extension() != ".spkcatalog") target += ".spkcatalog";
    if (fs::exists(target) || fs::is_symlink(target)) throw ApiError("exists", "choose a new destination");
    std::map<fs::path, bool> checked;
    if (protected_parent(fs::canonical(target.parent_path()), checked))
        throw ApiError("read_only", "choose a destination outside Capture One and Trash");

    const auto source_root = fs::canonical(source);
    if (session) {
        if (!mirror || mirror->kind_ != "catalog" || mirror->meta("origin_kind") != "none" ||
            !mirror->meta("copied_from").empty() || !fs::is_directory(source_root))
            throw ApiError("invalid_params", "use the open Capture One session's folder mirror");
        bool document = false;
        for (const auto& entry : fs::directory_iterator(source_root))
            if (lower_ext(entry.path().filename().string()) == "cosessiondb" && entry.is_regular_file()) document = true;
        auto q = mirror->db_.prepare("SELECT location_id FROM watched_folder");
        if (!document || !q.step() || fs::canonical(mirror->resolve_location(q.i64(0))) != source_root || q.step())
            throw ApiError("conflict", "the open session and its folder do not match");
    }
    // Build out of sight on the destination volume. A failed copy leaves the
    // source untouched and never replaces a pre-existing directory.
    const auto stage = target.parent_path() / (".spklib-copy-" + new_uuid());
    if (::mkdir(stage.c_str(), 0700)) throw ApiError("io", "cannot prepare the copy");
    const auto temp = stage / target.filename();
    std::error_code ec;
    try {
        std::unique_ptr<Library> lib;
        if (session) {
            // This is the app's catalog of references to the folder. No
            // Capture One session database or adjustment file is opened.
            fs::create_directory(temp);
            Db db(database_path(temp.string(), kind), Db::Mode::Create);
            auto backup = sqlite3_backup_init(db.raw(), "main", mirror->db_.raw(), "main");
            if (!backup) throw ApiError("io", "cannot snapshot the session index");
            auto rc = sqlite3_backup_step(backup, -1);
            if (sqlite3_backup_finish(backup) != SQLITE_OK || rc != SQLITE_DONE)
                throw ApiError("source_busy", "the session index changed during its copy");
            lib.reset(new Library(temp.string(), kind, std::move(db)));
            lib->upgrade(); // Only the newly-created copy, never the mirror.
            // Refresh only this copy of the index, before rebasing the
            // watched paths. The source is never opened for writing.
            auto selected = lib->db_.prepare("SELECT id FROM watched_folder");
            if (!selected.step()) throw ApiError("conflict", "the source session is no longer watched");
            const auto sync = lib->sync_watched(selected.i64(0), false);
            if (sync.value("offline", false) || sync.value("removed", int64_t(0)))
                throw ApiError("not_found", "the source session is offline");
            report = Json::object();
        } else {
            lib = copy_capture_one(source, temp.string(), params, mirror, report);
        }
        {
            Transaction t(lib->db_);
            lib->build_location_cache();
            if (session) {
                lib->set_meta_value("uuid", new_uuid());
                lib->set_meta_value("kind", "session");
                lib->set_meta_value("name", params.value("name", target.filename().string()));
                lib->db_.exec("DELETE FROM watched_folder; DELETE FROM scan_exclusion; DELETE FROM fs_intent;"
                              " DELETE FROM collection WHERE kind='in_library'");
            }
            lib->db_.exec("DELETE FROM image_identity");
            auto remember = lib->db_.prepare("INSERT INTO image_identity(image_id, identity) VALUES (?, ?)");
            auto locations = lib->db_.prepare("SELECT id FROM path_location ORDER BY id");
            auto files = lib->db_.prepare("SELECT id, file_name, origin_state FROM image WHERE location_id=?");
            auto relocate = lib->db_.prepare("UPDATE path_location SET base='library', root='', path=?,"
                                              " relinked_dir=NULL, volume=NULL WHERE id=?");
            ScanIdentity identify;
            int64_t count = 0;
            while (locations.step()) {
                const int64_t id = locations.i64(0);
                fs::path dir(lib->resolve_location(id)), relative;
                if (session) {
                    // Keep the user's Capture/Selects/Output/Trash hierarchy
                    // and any nonstandard subfolders. No paths may escape it.
                    relative = dir.lexically_normal().lexically_relative(fs::path(source).lexically_normal());
                    if (relative.empty() || *relative.begin() == "..")
                        throw ApiError("conflict", "a session path is outside its folder");
                    if (relative == ".") relative.clear();
                } else {
                    // Capture One may use the same folder name on several
                    // volumes. The location ID prevents collisions.
                    relative = fs::path("Originals") / std::to_string(id);
                }
                auto dest = temp / relative;
                files.bind(1, id);
                while (files.step()) {
                    if (files.text(2) != "present") continue;
                    const auto name = files.text(1);
                    if (name.empty() || name.find('\0') != std::string::npos || name != fs::path(name).filename()
                        || name == "." || name == ".." || kind_for_extension(name) == "other")
                        throw ApiError("unsupported", "the source has an unsupported picture");
                    auto original = dir / name, output = dest / name;
                    if (!fs::is_regular_file(fs::symlink_status(original)) ||
                        (session && !is_prefix_dir(source_root.string(), fs::canonical(original).string())))
                        throw ApiError("not_found", "reconnect all original photos before copying");
                    auto before = identify(original.string());
                    auto size = fs::file_size(original);
                    auto modified = fs::last_write_time(original);
                    fs::create_directories(dest);
                    fs::copy_file(original, output);
                    if (before != identify(original.string()) || size != fs::file_size(output) ||
                        modified != fs::last_write_time(original))
                        throw ApiError("source_busy", "a picture changed while copying");
                    auto key = identify(output.string());
                    if (key.empty() || key == before) throw ApiError("io", "the copy has no independent file identity");
                    remember.bind(1, files.i64(0)).bind(2, key);
                    remember.run();
                    ++count;
                }
                files.reset();
                relocate.bind(1, relative.string()).bind(2, id);
                relocate.run();
            }
            lib->db_.exec("UPDATE image SET inside_library=1; DELETE FROM copy_member; DELETE FROM copy_source;"
                          " DELETE FROM meta WHERE key='copied_from'");
            lib->locations_.reset();
            if (session) {
                auto role = lib->db_.prepare("INSERT INTO session_folder(role,location_id) VALUES(?,?)");
                for (std::string folder : {"Capture", "Selects", "Output", "Trash"}) {
                    fs::create_directories(temp / folder);
                    auto location = lib->ensure_location((temp / folder).string());
                    folder[0] = char(std::tolower(static_cast<unsigned char>(folder[0])));
                    role.bind(1, folder).bind(2, location);
                    role.run();
                }
                // A file a Capture One session already placed in its Trash
                // remains reversible in the new library, with a new identity.
                lib->db_.exec("UPDATE image SET trashed=1 WHERE location_id IN (SELECT id FROM path_location"
                              " WHERE path='Trash' OR path LIKE 'Trash/%')");
            }
            report["images"] = count;
            report["files_copied"] = count;
            t.commit();
        }
        lib.reset();
        if (::renamex_np(temp.c_str(), target.c_str(), RENAME_EXCL))
            throw ApiError(errno == EEXIST ? "exists" : "io", "cannot install the completed copy");
    } catch (...) {
        fs::remove_all(stage, ec);
        throw;
    }
    fs::remove(stage, ec);
    return open(target.string());
}

Json Library::update_copy(const Json& params) {
    std::string stored = meta("copied_from");
    if (stored.empty()) throw ApiError("read_only", "this library is not a copy of a Capture One catalog");
    Json cf = Json::parse(stored);
    const Json p = params.is_object() ? params : Json::object();
    const bool force = p.value("force", false), dry_run = p.value("dry_run", false);
    const std::string old_path = cf.value("path", std::string());
    std::string package = old_path;
    if (p.contains("source") && p["source"].is_string() && !p["source"].get<std::string>().empty()) package = p["source"].get<std::string>();
    c1::Located loc;
    try {
        loc = c1::locate(package);
    } catch (const std::exception& e) {
        throw ApiError("not_found", std::string("the Capture One catalog is not at ") + package +
                                        "; pass 'source' with its new place (" + e.what() + ")");
    }
    c1::Fingerprint fp = c1::fingerprint(loc.database);
    if (!force && loc.package == old_path && cf.contains("fingerprint") && c1::Fingerprint::from_json(cf["fingerprint"]) == fp)
        return {{"skipped", true}, {"reason", "unchanged since the copy or the last update"}, {"fingerprint", fp.to_json()}};

    auto t0 = std::chrono::steady_clock::now();
    SourceRead src = read_source(loc.package);
    // A moved catalog is the same catalog only if it is the same document.
    if (src.cat.document_uuid != cf.value("document_uuid", std::string()))
        throw ApiError("conflict", "a different Capture One catalog is at " + src.loc.package + " (document " + src.cat.document_uuid +
                                       ", this library was copied from " + cf.value("document_uuid", std::string()) + ")");
    auto t_read = std::chrono::steady_clock::now();
    Json report;
    {
        Transaction t(db_);
        const double now = now_unix();
        cf["path"] = src.loc.package;
        cf["database"] = src.loc.database;
        cf["format"] = src.cat.format;
        cf["fingerprint"] = src.snap.source.to_json();
        cf["updated_at"] = now;
        set_meta_value("copied_from", cf.dump());
        report = merge_capture_one(src.cat, src.loc.package, nullptr);
        report["skipped"] = false;
        report["dry_run"] = dry_run;
        report["document_uuid"] = src.cat.document_uuid;
        if (src.loc.package != old_path) report["moved_from"] = old_path;
        report["snapshot_attempts"] = src.snap.attempts;
        auto t_end = std::chrono::steady_clock::now();
        report["ms"] = {{"snapshot_and_read", std::chrono::duration<double, std::milli>(t_read - t0).count()},
                        {"write", std::chrono::duration<double, std::milli>(t_end - t_read).count()}};
        auto log = db_.prepare("INSERT INTO sync_log(at, report) VALUES (?, ?)");
        log.bind(1, now).bind(2, Json{{"update", report}}.dump());
        log.run();
        // A dry run reports what an update would do and keeps nothing of it.
        if (!dry_run) t.commit();
    }
    locations_.reset();
    return report;
}

}  // namespace spklib
