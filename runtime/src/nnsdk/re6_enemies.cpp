// Resident Evil 6: more enemies (the settings menu's Gameplay > More enemies: mhr.ini enemy_mult = 2 to 6, read each
// time a stage is opened: a change counts from the next stage, checkpoint or load; both sides of a co-op game need
// the same setting).
//
// (x2 to x6.) A stage's archive (nativeNXx64/arc/NX/sNNNN.arc, or sNNNNSoft.arc for Mercenaries and the like) is made again the
// first time the game opens it, into <data>/cache/enemies_v4_xN/, and that copy is what the game reads from then on:
// - its enemy sets (rSetInfo, type 0x15302ef4, "..._emNN": set group NN) get each common enemy (common_enemy: not
//   bosses, allies, civilians, corpses, event characters, nor those that can't die) N-1 more times, a step aside, as
//   far as the group's free IDs (0 to 31) go;
// - its FSMs (type 0x66b45610) that name set enemies one by one (a unit reference: mType 2, mNo0 the group, mNo1 the
//   ID) get the copies named after each original, so whatever spawns, moves or counts that enemy does its copies too
//   (a "kill them all" check then waits for the copies as well); actions that spawn a whole group take the copies as
//   they are.
// Every other entry is copied as it was (still compressed). Both formats are the engine's own: ARC version 7 (80-byte
// entries: name, type, compressed size, size with flags in the top 3 bits, offset; zlib) and XFS version 16 (a class
// table with each property's name, type and size, then the objects: u16 class*2+1 (0xfffe: none), u16 number, u64 size
// counting itself, then per property a u32 count and the values). An archive with no set to change is marked as
// such and read from the game as it is.

#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <utility>
#include <vector>

#include "nnsdk/ini.h"

namespace nnsdk {
namespace {

// ---- XFS -------------------------------------------------------------------------------------------------------------

struct Prop {
    std::string name;
    uint8_t type = 0, attr = 0;
    uint16_t size = 0;
};

struct Obj;
struct Value {
    std::vector<uint8_t> bytes;    // a scalar, a vector, a matrix... (or a string, without its 0)
    std::unique_ptr<Obj> obj;      // a class value (null: none)
    bool is_obj = false;
};

struct Obj {
    int cls = 0;
    std::vector<std::vector<Value>> fields;  // in the class's property order
};

struct Xfs {
    std::vector<uint8_t> head;  // the header and class table, as they were
    std::vector<std::vector<Prop>> classes;
    std::unique_ptr<Obj> root;
};

bool is_object(uint8_t t) { return t == 0x01 || t == 0x02; }
bool is_string(uint8_t t) { return t == 0x0e || t == 0x0f || t == 0x20; }
size_t fixed_size(const Prop& p) {
    switch (p.type) {
        case 0x03: case 0x04: case 0x08: return 1;
        case 0x05: case 0x09: return 2;
        case 0x06: case 0x0a: case 0x0c: return 4;
        case 0x07: case 0x0b: case 0x0d: return 8;
        case 0x14: return 16;
        default: return p.size;  // (matrices, boxes...: the size the class table gives)
    }
}

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    bool ok() const { return ok_; }
    size_t pos() const { return pos_; }
    void seek(size_t at) { pos_ = at; }
    template <class T> T get() {
        T v{};
        if (pos_ + sizeof v > n_) { ok_ = false; return v; }
        memcpy(&v, p_ + pos_, sizeof v);
        pos_ += sizeof v;
        return v;
    }
    bool take(size_t k, std::vector<uint8_t>& out) {
        if (pos_ + k > n_) return ok_ = false;
        out.assign(p_ + pos_, p_ + pos_ + k);
        pos_ += k;
        return true;
    }
    bool cstr(std::string& out) {
        const void* z = memchr(p_ + pos_, 0, n_ > pos_ ? n_ - pos_ : 0);
        if (!z) return ok_ = false;
        const size_t len = static_cast<const uint8_t*>(z) - (p_ + pos_);
        out.assign(reinterpret_cast<const char*>(p_ + pos_), len);
        pos_ += len + 1;
        return true;
    }
    const uint8_t* at(size_t o) const { return p_ + o; }
    size_t size() const { return n_; }

private:
    const uint8_t* p_;
    size_t n_, pos_ = 0;
    bool ok_ = true;
};

std::unique_ptr<Obj> read_obj(Reader& r, const Xfs& x, int depth, bool& ok) {
    const uint16_t a = r.get<uint16_t>();
    r.get<uint16_t>();  // (its number: given again when written)
    if (a == 0 || a == 0xfffe) return nullptr;
    const int cls = a >> 1;
    if (!(a & 1) || cls >= static_cast<int>(x.classes.size()) || depth > 64) { ok = false; return nullptr; }
    const size_t start = r.pos();
    const uint64_t size = r.get<uint64_t>();
    auto o = std::make_unique<Obj>();
    o->cls = cls;
    for (const Prop& p : x.classes[cls]) {
        const uint32_t n = r.get<uint32_t>();
        if (!r.ok() || n > 1000000) { ok = false; return nullptr; }
        std::vector<Value> vals(n);
        for (Value& v : vals) {
            if (is_object(p.type)) {
                v.is_obj = true;
                v.obj = read_obj(r, x, depth + 1, ok);
                if (!ok) return nullptr;
            } else if (is_string(p.type)) {
                std::string s;
                if (!r.cstr(s)) { ok = false; return nullptr; }
                v.bytes.assign(s.begin(), s.end());
            } else if (!r.take(fixed_size(p), v.bytes)) {
                ok = false;
                return nullptr;
            }
        }
        o->fields.push_back(std::move(vals));
    }
    if (!r.ok() || r.pos() != start + size) { ok = false; return nullptr; }
    return o;
}

bool parse(const std::vector<uint8_t>& b, Xfs& x) {
    if (b.size() < 0x18 || memcmp(b.data(), "XFS", 4) != 0) return false;
    uint16_t ver;
    memcpy(&ver, &b[4], 2);
    if (ver != 16) return false;  // (the Switch's, 64-bit)
    Reader r(b.data(), b.size());
    r.seek(0x10);
    const uint32_t count = r.get<uint32_t>(), defsize = r.get<uint32_t>();
    const size_t base = 0x18;
    if (count > 4096 || base + defsize > b.size()) return false;
    for (uint32_t i = 0; i < count; ++i) {
        r.seek(base + i * 8);
        const uint64_t off = r.get<uint64_t>();
        r.seek(base + off);
        r.get<uint32_t>();  // (the class's DTI hash)
        r.get<uint32_t>();
        const uint64_t nprops = r.get<uint64_t>();
        if (!r.ok() || nprops > 4096) return false;
        std::vector<Prop> props;
        for (uint64_t k = 0; k < nprops; ++k) {
            const size_t at = base + off + 0x10 + k * 0x50;
            r.seek(at);
            const uint64_t name = r.get<uint64_t>();
            Prop p;
            p.type = r.get<uint8_t>();
            p.attr = r.get<uint8_t>();
            p.size = r.get<uint16_t>();
            if (!r.ok() || base + name >= b.size()) return false;
            Reader rn(b.data(), b.size());
            rn.seek(base + name);
            if (!rn.cstr(p.name)) return false;
            props.push_back(p);
        }
        x.classes.push_back(std::move(props));
    }
    x.head.assign(b.begin(), b.begin() + base + defsize);
    r.seek(base + defsize);
    bool ok = true;
    x.root = read_obj(r, x, 0, ok);
    return ok && x.root && r.pos() == b.size();
}

void write_obj(std::vector<uint8_t>& out, const Obj* o, const Xfs& x, uint32_t& number) {
    auto put = [&](const void* p, size_t n) { out.insert(out.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
    if (!o) {
        const uint16_t none[2] = {0xfffe, 0};
        put(none, 4);
        return;
    }
    const uint16_t head[2] = {static_cast<uint16_t>(o->cls << 1 | 1), static_cast<uint16_t>(number++)};
    put(head, 4);
    const size_t at = out.size();
    out.resize(at + 8);
    const auto& props = x.classes[o->cls];
    for (size_t i = 0; i < props.size(); ++i) {
        const uint32_t n = static_cast<uint32_t>(o->fields[i].size());
        put(&n, 4);
        for (const Value& v : o->fields[i]) {
            if (v.is_obj) {
                write_obj(out, v.obj.get(), x, number);
            } else {
                put(v.bytes.data(), v.bytes.size());
                if (is_string(props[i].type)) out.push_back(0);
            }
        }
    }
    const uint64_t size = out.size() - at;
    memcpy(&out[at], &size, 8);
}

std::vector<uint8_t> write(const Xfs& x) {
    std::vector<uint8_t> out = x.head;
    uint32_t number = 0;
    write_obj(out, x.root.get(), x, number);
    memcpy(&out[8], &number, 4);  // (the header's object count)
    return out;
}

std::unique_ptr<Obj> clone(const Obj* o) {
    if (!o) return nullptr;
    auto c = std::make_unique<Obj>();
    c->cls = o->cls;
    for (const auto& vals : o->fields) {
        std::vector<Value> nv(vals.size());
        for (size_t i = 0; i < vals.size(); ++i) {
            nv[i].bytes = vals[i].bytes;
            nv[i].is_obj = vals[i].is_obj;
            nv[i].obj = clone(vals[i].obj.get());
        }
        c->fields.push_back(std::move(nv));
    }
    return c;
}

int prop_index(const Xfs& x, int cls, const char* name) {
    const auto& props = x.classes[cls];
    for (size_t i = 0; i < props.size(); ++i)
        if (props[i].name == name) return static_cast<int>(i);
    return -1;
}

std::vector<Value>* field(const Xfs& x, Obj* o, const char* name) {
    if (!o) return nullptr;
    const int i = prop_index(x, o->cls, name);
    return i < 0 ? nullptr : &o->fields[i];
}

template <class T> bool get(const Xfs& x, Obj* o, const char* name, T& out) {
    auto* f = field(x, o, name);
    if (!f || f->size() != 1 || (*f)[0].bytes.size() < sizeof(T)) return false;
    memcpy(&out, (*f)[0].bytes.data(), sizeof(T));
    return true;
}
// (a field's bytes as they are: n of them, a vector's four floats)
void set_bytes(const Xfs& x, Obj* o, const char* name, const void* v, size_t n) {
    auto* f = field(x, o, name);
    if (f && f->size() == 1 && (*f)[0].bytes.size() == n) memcpy((*f)[0].bytes.data(), v, n);
}

// An integer field of any width (1, 2 or 4 bytes; signed by its type), read and written in that width
bool get_int(const Xfs& x, Obj* o, const char* name, int32_t& out) {
    const int i = o ? prop_index(x, o->cls, name) : -1;
    if (i < 0 || o->fields[i].size() != 1) return false;
    const auto& b = o->fields[i][0].bytes;
    const uint8_t t = x.classes[o->cls][i].type;
    if (b.size() == 1) out = t == 0x08 ? int32_t(int8_t(b[0])) : int32_t(b[0]);
    else if (b.size() == 2) { int16_t v; memcpy(&v, b.data(), 2); out = t == 0x09 ? int32_t(v) : int32_t(uint16_t(v)); }
    else if (b.size() == 4) memcpy(&out, b.data(), 4);
    else return false;
    return true;
}
void set_int(const Xfs& x, Obj* o, const char* name, int32_t v) {
    auto* f = field(x, o, name);
    if (f && f->size() == 1 && (*f)[0].bytes.size() <= 4) memcpy((*f)[0].bytes.data(), &v, (*f)[0].bytes.size());
}
std::string text(const Xfs& x, Obj* o, const char* name) {
    auto* f = field(x, o, name);
    return f && f->size() == 1 ? std::string((*f)[0].bytes.begin(), (*f)[0].bytes.end()) : std::string();
}

// ---- the changes -----------------------------------------------------------------------------------------------------

using Copies = std::map<std::pair<int32_t, int32_t>, std::vector<int32_t>>;  // (group, ID) -> the copies' IDs

// The enemies worth more of: zombies, J'avo, dogs and the like (checked against every stage's sets, 2026-11-27). Not bosses and mid-bosses, allies, civilians and the
// story's people, corpses, nor anything a cutscene or event places (found by the names the sets give them)
bool common_enemy(const std::string& unit, const std::string& name) {
    if (unit.size() != 7 || unit.compare(0, 3, "uEm") != 0) return false;
    const int id = atoi(unit.c_str() + 3);
    if (id >= 3000 && id < 5000) return false;             // Gnezdo, Deborah, Oglomann... (bosses)
    if (id >= 6000) return false;                           // bosses, rats, crows
    static const int not_these[] = {5015, 5050, 5457, 5500, 5600, 5610};  // a corpse, BSAA soldiers, an old lady,
    for (int n : not_these)                                               // the Shrieker, Whoopers
        if (id == n) return false;
    if (id >= 5100 && id < 5200 && id != 5181 && id != 5191) return false;  // civilians (5181, 5191: police, firemen zombies)
    if (id >= 5450 && id < 5500) return false;              // the survivors (Ben, Alex, Nancy...), Jake's grabber
    if (id >= 5070 && id < 5090) return false;              // Chris's civilians and their families
    if (id >= 5300 && id < 5350) return false;              // corpses, hostages, the ones calling for help
    if (id >= 5800) return false;                           // BSAA soldiers (Marco, Keaton...), helicopters
    std::string low = name;
    for (char& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    static const char* const words[] = {"shitai", "sitai", "\xe6\xad\xbb\xe4\xbd\x93" /* 死体 */, "npc", "shimin", "simin",
                                        "dummy", "ev_", "hostage", "helpme", "bsaa", "staff", "demo"};
    for (const char* w : words)
        if (low.find(w) != std::string::npos) return false;
    return true;
}

// A set file: each common enemy n-1 more times, as far as the group has room. False if nothing changed.
// A group holds IDs 0 to 31 only: no stage of the game goes past 31 (nor past group 31), and the engine keeps a set
// enemy's state by its ID modulo 32, so a copy with ID 32 + k was the same enemy as ID k: killing one killed the other
// (seen in Mercenaries at x3, 2026-11-28). The copies take the group's free IDs, one round at a time (every enemy's
// first copy, then every second one...), so a full group gets fewer copies, spread over its enemies.
constexpr int32_t kIdsPerGroup = 32;
bool more_in_set(Xfs& x, int group, int n, Copies& copies, int& added, int& left_out) {
    auto* infos = field(x, x.root.get(), "mSetInfos");
    if (!infos) return false;
    std::vector<bool> used(kIdsPerGroup);
    for (Value& v : *infos) {
        int32_t id;
        if (v.obj && get_int(x, v.obj.get(), "mID", id) && id >= 0 && id < kIdsPerGroup) used[id] = true;
    }
    std::vector<int32_t> free_ids;
    for (int32_t id = 0; id < kIdsPerGroup; ++id)
        if (!used[id]) free_ids.push_back(id);
    std::vector<std::pair<Obj*, int32_t>> originals;  // (the common enemies, their IDs)
    for (Value& v : *infos) {
        Obj* si = v.obj.get();
        int32_t id;
        if (!si || !get_int(x, si, "mID", id)) continue;
        auto* pinfo = field(x, si, "mpInfo");
        Obj* info = pinfo && pinfo->size() == 1 ? (*pinfo)[0].obj.get() : nullptr;
        int32_t no_dead = 0, npc = 0;
        if (!info || !common_enemy(text(x, si, "mUnitClass"), text(x, info, "mName"))) continue;
        if ((get_int(x, info, "mIsNoDead", no_dead) && no_dead) || (get_int(x, info, "mNpcStatus", npc) && npc)) continue;
        originals.emplace_back(si, id);
    }
    std::vector<Value> extra;
    size_t next = 0;
    for (int k = 1; k < n; ++k) {
        for (auto [si, id] : originals) {
            if (next == free_ids.size()) {
                ++left_out;
                continue;
            }
            const int32_t nid = free_ids[next++];
            Value c;
            c.is_obj = true;
            c.obj = clone(si);
            set_int(x, c.obj.get(), "mID", nid);
            Obj* ci = (*field(x, c.obj.get(), "mpInfo"))[0].obj.get();
            float pos[4];
            if (get(x, ci, "mPosition", pos)) {  // (a step aside: around the original, 35 cm out; 60 from x4)
                const float a = 6.2831853f * k / n, r = n <= 3 ? 35.0f : 60.0f;
                pos[0] += r * std::cos(a);
                pos[2] += r * std::sin(a);
                set_bytes(x, ci, "mPosition", pos, sizeof pos);
            }
            copies[{group, id}].push_back(nid);
            extra.push_back(std::move(c));
            ++added;
        }
    }
    if (extra.empty()) return false;
    for (Value& v : extra) infos->push_back(std::move(v));
    return true;
}

// An FSM: the copies named after each set enemy it names. False if nothing changed.
bool more_in_fsm(Xfs& x, const Copies& copies) {
    std::vector<bool> unit_class(x.classes.size());
    bool any = false;
    for (size_t c = 0; c < x.classes.size(); ++c)
        any |= unit_class[c] = prop_index(x, int(c), "mType") >= 0 && prop_index(x, int(c), "mNo0") >= 0 &&
                               prop_index(x, int(c), "mNo1") >= 0;
    if (!any) return false;
    bool changed = false;
    std::vector<Obj*> stack{x.root.get()};
    while (!stack.empty()) {
        Obj* o = stack.back();
        stack.pop_back();
        if (!o) continue;
        for (auto& vals : o->fields) {
            bool units = !vals.empty();
            for (const Value& v : vals) units = units && v.is_obj && v.obj && unit_class[v.obj->cls];
            if (units) {
                std::vector<Value> nv;
                for (Value& v : vals) {
                    int32_t type = 0, g = 0, id = 0;
                    get_int(x, v.obj.get(), "mType", type);
                    get_int(x, v.obj.get(), "mNo0", g);
                    get_int(x, v.obj.get(), "mNo1", id);
                    const Obj* orig = v.obj.get();
                    nv.push_back(std::move(v));  // (the original, then its copies after it)
                    auto it = type == 2 ? copies.find({g, id}) : copies.end();
                    if (it == copies.end()) continue;
                    for (int32_t nid : it->second) {
                        Value c;
                        c.is_obj = true;
                        c.obj = clone(orig);
                        set_int(x, c.obj.get(), "mNo1", nid);
                        nv.push_back(std::move(c));
                        changed = true;
                    }
                }
                vals = std::move(nv);
            } else {
                for (Value& v : vals)
                    if (v.is_obj) stack.push_back(v.obj.get());
            }
        }
    }
    return changed;
}

// ---- ARC -------------------------------------------------------------------------------------------------------------

struct Entry {
    std::string name;
    uint32_t type, csize, dsize, flags, offset;
};

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? n : 0);
    const bool ok = n > 0 && fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

bool inflate_entry(const std::vector<uint8_t>& arc, const Entry& e, std::vector<uint8_t>& out) {
    if (size_t{e.offset} + e.csize > arc.size()) return false;
    out.resize(e.dsize);
    uLongf n = e.dsize;
    return uncompress(out.data(), &n, &arc[e.offset], e.csize) == Z_OK && n == e.dsize;
}

// The archive with more enemies (empty: nothing in it to change, or it couldn't be read)
std::vector<uint8_t> more_enemies(const std::vector<uint8_t>& arc, int n, std::string& log) {
    if (arc.size() < 8 || memcmp(arc.data(), "ARC", 4) != 0) return {};
    uint16_t ver, count;
    memcpy(&ver, &arc[4], 2);
    memcpy(&count, &arc[6], 2);
    if (ver != 7 || 8 + size_t{count} * 80 > arc.size()) return {};
    std::vector<Entry> es(count);
    for (int i = 0; i < count; ++i) {
        const uint8_t* p = &arc[8 + i * 80];
        es[i].name.assign(reinterpret_cast<const char*>(p), strnlen(reinterpret_cast<const char*>(p), 64));
        uint32_t ds;
        memcpy(&es[i].type, p + 64, 4);
        memcpy(&es[i].csize, p + 68, 4);
        memcpy(&ds, p + 72, 4);
        memcpy(&es[i].offset, p + 76, 4);
        es[i].dsize = ds & 0x1fffffff;
        es[i].flags = ds >> 29;
    }
    static const std::regex set_name(R"(_em(\d+)$)");
    Copies copies;
    std::map<int, std::vector<uint8_t>> changed;
    int added = 0, groups = 0, left_out = 0;
    std::vector<uint8_t> raw;
    for (int i = 0; i < count; ++i) {
        std::smatch m;
        if (es[i].type != 0x15302ef4 || !std::regex_search(es[i].name, m, set_name)) continue;
        Xfs x;
        if (!inflate_entry(arc, es[i], raw) || !parse(raw, x)) continue;
        if (more_in_set(x, std::stoi(m[1]), n, copies, added, left_out)) changed[i] = write(x), ++groups;
    }
    if (copies.empty()) return {};
    int fsms = 0;
    for (int i = 0; i < count; ++i) {
        if (es[i].type != 0x66b45610) continue;
        Xfs x;
        if (!inflate_entry(arc, es[i], raw) || !parse(raw, x)) continue;
        if (more_in_fsm(x, copies)) changed[i] = write(x), ++fsms;
    }
    // The new archive: the header and table (to the first entry's offset, as before), then the entries in their order
    uint32_t first = UINT32_MAX;
    for (const Entry& e : es) first = std::min(first, e.offset);
    std::vector<uint8_t> out(arc.begin(), arc.begin() + first);
    std::vector<int> order(count);
    for (int i = 0; i < count; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](int a, int b) { return es[a].offset < es[b].offset; });
    for (int i : order) {
        const uint32_t at = static_cast<uint32_t>(out.size());
        uint32_t csize, dsize;
        if (auto it = changed.find(i); it != changed.end()) {
            uLongf len = compressBound(it->second.size());
            std::vector<uint8_t> z(len);
            if (compress2(z.data(), &len, it->second.data(), it->second.size(), 6) != Z_OK) return {};
            out.insert(out.end(), z.begin(), z.begin() + len);
            csize = static_cast<uint32_t>(len);
            dsize = static_cast<uint32_t>(it->second.size());
        } else {
            out.insert(out.end(), arc.begin() + es[i].offset, arc.begin() + es[i].offset + es[i].csize);
            csize = es[i].csize;
            dsize = es[i].dsize;
        }
        const uint32_t ds = dsize | es[i].flags << 29;
        memcpy(&out[8 + i * 80 + 68], &csize, 4);
        memcpy(&out[8 + i * 80 + 72], &ds, 4);
        memcpy(&out[8 + i * 80 + 76], &at, 4);
    }
    log = std::to_string(added) + " enemies added in " + std::to_string(groups) + " sets, " + std::to_string(fsms) +
          " FSMs naming them" + (left_out ? ", " + std::to_string(left_out) + " left out (groups full: 32 IDs each)" : "");
    return out;
}

int own_setting() {
    const int v = static_cast<int>(ini::number("enemy_mult"));
    return v >= 2 && v <= 6 ? v : 1;
}

// In someone else's network: the host's setting (ldn.cpp, its SETTINGS frame), 0 when not
std::atomic<int> g_host_mult{0};

// The multiplier for a stage opened now: the host's while in its network, else mhr.ini's enemy_mult as it is now (read
// when a stage's archive is opened, so a change in the menu counts from the next stage, checkpoint or load; the stage
// being played keeps what it was opened with)
int multiplier() {
    const int host = g_host_mult.load();
    const int m = host >= 1 ? host : own_setting();
    static int last = -1;
    if (m != last) {
        last = m;
        printf("[enemies] more enemies: %s%s\n", m > 1 ? ("x" + std::to_string(m)).c_str() : "off",
               host >= 1 ? " (the host's)" : "");
    }
    return m;
}

}  // namespace

// From fs.cpp: the file the game should read for rest (a RomFS path) found at host. Its more-enemies copy, made now if
// it isn't there yet, for a stage archive while the setting is on; else host itself.
std::string re6_enemy_file(const std::string& rest, const std::string& host) {
    static const std::regex stage(R"(^nativeNXx64/arc/NX/(s\d{4}(Soft)?\.arc)$)");
    std::smatch m;
    if (rest.compare(0, 20, "nativeNXx64/arc/NX/s") != 0 || !std::regex_match(rest, m, stage)) return host;
    const int n = multiplier();
    if (n < 2) return host;
    const std::string dir = ini::data_dir() + "/cache", sub = dir + "/enemies_v4_x" + std::to_string(n);  // (v4: change it when the rules change)
    const std::string out = sub + "/" + m[1].str(), none = out + ".none";
    struct stat src, dst;
    if (stat(host.c_str(), &src) != 0) return host;
    static std::mutex mutex;  // (one stage made at a time; whoever asks meanwhile waits for it)
    std::lock_guard lock(mutex);
    // (made from this same game file: the copy is newer than it)
    if (stat(none.c_str(), &dst) == 0 && dst.st_mtime >= src.st_mtime) return host;
    if (stat(out.c_str(), &dst) == 0 && dst.st_mtime >= src.st_mtime && dst.st_size > 0) return out;
    mkdir(dir.c_str(), 0775);
    mkdir(sub.c_str(), 0775);
    std::vector<uint8_t> arc;
    if (!read_file(host, arc)) return host;
    std::string log;
    const std::vector<uint8_t> more = more_enemies(arc, n, log);
    if (more.empty()) {
        fclose(fopen(none.c_str(), "wb"));
        printf("[enemies x%d] %s: nothing to add\n", n, m[1].str().c_str());
        fflush(stdout);
        return host;
    }
    const std::string tmp = out + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    const bool ok = f && fwrite(more.data(), 1, more.size(), f) == more.size();
    if (f) fclose(f);
    if (!ok || rename(tmp.c_str(), out.c_str()) != 0) {
        unlink(tmp.c_str());
        printf("[enemies x%d] %s: couldn't write the copy\n", n, m[1].str().c_str());
        fflush(stdout);
        return host;
    }
    printf("[enemies x%d] %s: %s\n", n, m[1].str().c_str(), log.c_str());
    fflush(stdout);
    return out;
}

int re6_enemy_multiplier() { return multiplier(); }
int re6_enemy_own_setting() { return own_setting(); }

// A message for the player: <data>/notice.txt, which the app shows as a toast and deletes (GameActivity.pollNotice).
// The menu's language picks the line: the app reads the one for its language.
void post_notice(const std::string& english, const std::string& chinese) {
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    if (FILE* f = fopen((ini::data_dir() + "/notice.txt").c_str(), "a")) {
        fprintf(f, "%s\t%s\n", english.c_str(), chinese.c_str());
        fclose(f);
    }
}

void re6_enemy_set_host(int mult) {
    const int m = mult >= 1 && mult <= 6 ? mult : 0;
    const int was = g_host_mult.exchange(m);
    if (m == was) return;
    if (m >= 1) {
        const int own = own_setting();
        const std::string x = m > 1 ? "x" + std::to_string(m) : "off", zx = m > 1 ? "×" + std::to_string(m) : "关";
        post_notice("Synced with the host: More enemies " + x + (m != own ? " (yours is set aside for this game)" : ""),
                    "已同步主机设置：多倍敌人 " + zx + (m != own ? "（本局暂不使用你自己的设置）" : ""));
    } else if (was >= 1 && was != own_setting()) {
        post_notice("Left the host: More enemies back to your own setting",
                    "已离开主机：多倍敌人恢复为你自己的设置");
    }
}

}  // namespace nnsdk
