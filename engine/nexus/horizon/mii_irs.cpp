// SPDX-License-Identifier: GPL-3.0-or-later
// mii:u and mii:e, the Mii characters, and irs, the infrared camera of the right Joy-Con.
// Mii: command numbers and the character layout from libnx (services/mii.h; ISC, read, not copied), the
// commands libnx lacks, the value ranges and the result codes from Lichii's service. The player's own Miis
// are the ones NEXUS's Mii editor writes to the user's Mii database (app/mii.go has the format); they are
// only read here. The ready-made characters are NEXUS's own instead of Nintendo's.
// A random character takes any
// value of the documented ranges that fits the request.
// irs: layouts from libnx's irs.h and irs.c. No controller NEXUS offers has the camera, so every camera
// reports "unsupported", which games handle (they ask for a right Joy-Con). Original NEXUS code.
#include <algorithm>
#include <array>
#include <cstring>
#include <random>

#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"

namespace nexus::horizon {
namespace {
constexpr kernel::Result MiiError(u32 d) { return kernel::Result{126, d}; }
constexpr u32 kInvalidArgument = 1, kNotUpdated = 3, kNotFound = 4, kInvalidCharInfo = 100, kPermissionDenied = 203, kTestModeOnly = 204;

// One byte of the character after its id and name, in the layout's order, and the largest value it may have.
enum Field : u32 {
    FontRegion, Color, Gender, Height, Build, Type, RegionMove, FaceType, FaceColor, Wrinkle, Makeup, Hair, HairColor, HairFlip,
    Eye, EyeColor, EyeScale, EyeAspect, EyeRotate, EyeX, EyeY, Brow, BrowColor, BrowScale, BrowAspect, BrowRotate, BrowX, BrowY,
    Nose, NoseScale, NoseY, Mouth, MouthColor, MouthScale, MouthAspect, MouthY, BeardColor, Beard, Mustache, MustacheScale, MustacheY,
    Glass, GlassColor, GlassScale, GlassY, Mole, MoleScale, MoleX, MoleY, Padding, FieldCount
};
constexpr std::array<u8, FieldCount> kMax = {
    3, 11, 1, 127, 127, 1, 3, 11, 9, 11, 11, 131, 99, 1,
    59, 99, 7, 6, 7, 12, 18, 23, 99, 8, 6, 11, 12, 18,
    17, 8, 18, 35, 99, 8, 6, 18, 99, 6, 6, 8, 16,
    19, 99, 7, 20, 1, 8, 16, 30, 0};
struct CharInfo {
    std::array<u8, 16> id{};
    std::array<u16, 11> name{}; // UTF-16, ended by 0
    std::array<u8, FieldCount> f{};
};
static_assert(sizeof(CharInfo) == 0x58);
struct CharInfoElement { CharInfo info; u32 source; };
static_assert(sizeof(CharInfoElement) == 0x5C);
constexpr u32 kFromDatabase = 1, kFromDefaults = 2; // SourceFlag; an element's Source is 0 (own) or 1

bool Valid(const CharInfo& m) {
    if ((m.id[8] & 0xC0) != 0x80 || m.name[0] == 0 || m.name[10] != 0) return false; // an RFC 4122 id
    for (u32 i = 0; i < FieldCount; ++i) if (m.f[i] > kMax[i]) return false;
    return m.f[BrowY] >= 3;
}
CharInfo Plain() { // an average face: every feature in its middle position
    CharInfo m;
    m.f[Height] = m.f[Build] = 64;
    m.f[EyeScale] = 4; m.f[EyeAspect] = 3; m.f[EyeRotate] = 4; m.f[EyeX] = 2; m.f[EyeY] = 12;
    m.f[BrowScale] = 4; m.f[BrowAspect] = 3; m.f[BrowRotate] = 6; m.f[BrowX] = 2; m.f[BrowY] = 10;
    m.f[NoseScale] = 4; m.f[NoseY] = 9;
    m.f[MouthScale] = 4; m.f[MouthAspect] = 3; m.f[MouthY] = 13;
    m.f[MustacheScale] = 4; m.f[MustacheY] = 10;
    m.f[GlassScale] = 4; m.f[GlassY] = 10;
    m.f[MoleScale] = 4; m.f[MoleX] = 2; m.f[MoleY] = 20;
    const char16_t name[] = u"no name";
    std::copy(std::begin(name), std::end(name), m.name.begin());
    return m;
}
// The player's Miis: the console's database file, 100 slots of 0x44 bytes (packed features, name, id,
// checksums) after a magic number, then the version, the number used and a checksum of it all.
struct Packed { Field field; u8 word, bit, width; };
constexpr Packed kPacked[] = {
    {Hair, 0, 0, 8}, {Height, 0, 8, 7}, {Mole, 0, 15, 1}, {Build, 0, 16, 7}, {HairFlip, 0, 23, 1}, {HairColor, 0, 24, 7}, {Type, 0,
    31, 1}, {EyeColor, 1, 0, 7}, {Gender, 1, 7, 1}, {BrowColor, 1, 8, 7}, {MouthColor, 1, 16, 7}, {BeardColor, 1, 24, 7}, {GlassColor,
    2, 0, 7}, {Eye, 2, 8, 6}, {RegionMove, 2, 14, 2}, {Mouth, 2, 16, 6}, {FontRegion, 2, 22, 2}, {EyeY, 2, 24, 5}, {GlassScale, 2, 29,
    3}, {Brow, 3, 0, 5}, {Mustache, 3, 5, 3}, {Nose, 3, 8, 5}, {Beard, 3, 13, 3}, {NoseY, 3, 16, 5}, {MouthAspect, 3, 21, 3}, {MouthY,
    3, 24, 5}, {BrowAspect, 3, 29, 3}, {MustacheY, 4, 0, 5}, {EyeRotate, 4, 5, 3}, {GlassY, 4, 8, 5}, {EyeAspect, 4, 13, 3}, {MoleX,
    4, 16, 5}, {EyeScale, 4, 21, 3}, {MoleY, 4, 24, 5}, {Glass, 5, 0, 5}, {Color, 5, 8, 4}, {FaceType, 5, 12, 4}, {FaceColor, 5, 16,
    4}, {Wrinkle, 5, 20, 4}, {Makeup, 5, 24, 4}, {EyeX, 5, 28, 4}, {BrowScale, 6, 0, 4}, {BrowRotate, 6, 4, 4}, {BrowX, 6, 8, 4},
    {BrowY, 6, 12, 4}, {NoseScale, 6, 16, 4}, {MouthScale, 6, 20, 4}, {MustacheScale, 6, 24, 4}, {MoleScale, 6, 28, 4}};
static_assert(std::size(kPacked) == FieldCount - 1);
constexpr size_t kSlot = 0x44, kSlots = 100, kTail = 4 + kSlots * kSlot;
u16 Crc(const u8* p, size_t n) { // CRC-16/CCITT
    u32 crc = 0;
    for (size_t i = 0; i < n; ++i) {
        crc ^= u32{p[i]} << 8;
        for (int k = 0; k < 8; ++k) crc = (crc << 1) ^ (crc & 0x8000 ? 0x1021 : 0);
        crc &= 0xFFFF;
    }
    return static_cast<u16>(crc);
}
bool Sealed(const u8* p, size_t n) { const u16 c = Crc(p, n); return p[n] == c >> 8 && p[n + 1] == (c & 0xFF); } // (stored big-endian)
std::vector<CharInfo> ReadDatabase(const std::vector<u8>& b) {
    std::vector<CharInfo> out;
    if (b.size() != kTail + 4 || std::memcmp(b.data(), "NFDB", 4) != 0 || b[kTail] != 1 || b[kTail + 1] >= kSlots || !Sealed(b.data(), kTail + 2)) return out;
    for (size_t i = 0; i < b[kTail + 1]; ++i) {
        const u8* e = b.data() + 4 + i * kSlot;
        if (!Sealed(e, 0x40)) continue;
        u32 words[7];
        std::memcpy(words, e, sizeof words);
        CharInfo m;
        for (const Packed& p : kPacked) m.f[p.field] = static_cast<u8>(words[p.word] >> p.bit & ((1u << p.width) - 1));
        m.f[BrowY] += 3;
        std::memcpy(m.name.data(), e + 0x1C, 20);
        std::memcpy(m.id.data(), e + 0x30, 16);
        if (Valid(m) && m.f[Type] == 0) out.push_back(m); // (special characters are listed only with a special key)
    }
    return out;
}
constexpr u32 kDefaults = 8;
CharInfo Default(u32 i) { // eight characters of NEXUS's own: hair, colours and eyes differ
    static constexpr u8 hair[kDefaults] = {33, 23, 30, 36, 12, 40, 14, 47}, face[kDefaults] = {0, 1, 2, 4, 0, 1, 2, 5}, eye[kDefaults] = {2, 4, 8, 9, 2, 4, 12, 28};
    CharInfo m = Plain();
    const char id[] = "NEXUS-Mii-";
    std::copy_n(id, 10, m.id.begin());
    m.id[6] = 0x40 | (m.id[6] & 0xF);
    m.id[8] = 0x80;
    m.id[15] = static_cast<u8>(i + 1);
    m.f[Color] = static_cast<u8>(i);
    m.f[Gender] = i >= kDefaults / 2;
    m.f[Hair] = hair[i];
    m.f[HairColor] = m.f[BrowColor] = static_cast<u8>(i % 8);
    m.f[FaceColor] = face[i];
    m.f[Eye] = eye[i];
    m.f[Brow] = static_cast<u8>(i % 4 + (i >= kDefaults / 2 ? 0 : 6));
    m.f[Nose] = 1;
    m.f[Mouth] = 23;
    return m;
}
CharInfo Random(u32 age, u32 gender, u32 race) { // age 0 young, 1 normal, 2 old; gender 0 male, 1 female; race 0-2; each may be "all"
    static thread_local std::mt19937 rng{std::random_device{}()};
    auto below = [&](u32 n) { return static_cast<u8>(std::uniform_int_distribution<u32>(0, n - 1)(rng)); };
    auto near = [&](u32 mid, u32 by) { return static_cast<u8>(mid - by + below(2 * by + 1)); };
    CharInfo m = Plain();
    for (u8& b : m.id) b = below(256);
    m.id[6] = 0x40 | (m.id[6] & 0xF); // version 4
    m.id[8] = 0x80 | (m.id[8] & 0x3F);
    if (age > 2) age = below(3);
    if (gender > 1) gender = below(2);
    if (race > 2) race = below(3);
    m.f[Gender] = static_cast<u8>(gender);
    m.f[Color] = below(12);
    m.f[FaceType] = below(12);
    static constexpr u8 skin[3][3] = {{3, 4, 9}, {0, 5, 6}, {0, 1, 2}}; // libnx's MiiFaceColor 0-2, as FacelineColor
    m.f[FaceColor] = skin[race][below(3)];
    m.f[Wrinkle] = age == 2 ? below(12) : 0;
    m.f[Hair] = below(132);
    m.f[HairColor] = age == 2 && below(2) ? 6 : below(8); // 6 is grey
    m.f[BrowColor] = m.f[BeardColor] = m.f[HairColor];
    m.f[HairFlip] = below(2);
    m.f[Eye] = below(60); m.f[EyeColor] = static_cast<u8>(8 + below(6)); m.f[EyeScale] = near(4, 1); m.f[EyeRotate] = near(4, 1); m.f[EyeX] = near(2, 1);
    m.f[Brow] = below(24); m.f[BrowRotate] = near(6, 1);
    m.f[Nose] = below(18); m.f[NoseScale] = near(4, 1);
    m.f[Mouth] = below(36); m.f[MouthColor] = static_cast<u8>(19 + below(5)); m.f[MouthScale] = near(4, 1);
    if (gender == 0 && age > 0 && below(5) == 0) { m.f[Beard] = below(6); m.f[Mustache] = below(6); }
    if (below(5) == 0) { m.f[Glass] = static_cast<u8>(1 + below(8)); m.f[GlassColor] = 8; }
    return m;
}

HandlerStatus Fail(CmifContext& c, kernel::Result r) { c.result = r; return kReplied; }

std::shared_ptr<kernel::ServiceObject> MakeDatabase(bool system, std::shared_ptr<const std::vector<CharInfo>> own) {
    auto s = std::make_shared<TableService>("IDatabaseService");
    auto flag = [](CmifContext& c, u32& f) { return c.In(0, f); };
    s->On(0, [flag](CmifContext& c) { u32 f; if (!flag(c, f)) return c.Gap("mii: IsUpdated without its source"); c.Out<u8>(0); return kReplied; }); // nothing edits Miis while a game runs
    s->On(1, Returns<u8>(0)); // IsFullDatabase
    s->On(2, [flag, own](CmifContext& c) { u32 f; if (!flag(c, f)) return c.Gap("mii: GetCount without its source"); c.Out<u32>((f & kFromDatabase ? static_cast<u32>(own->size()) : 0) + (f & kFromDefaults ? kDefaults : 0)); return kReplied; });
    auto get = [flag, own](bool elements) {
        return [=](CmifContext& c) {
            u32 f = 0;
            if (!flag(c, f)) return c.Gap("mii: Get without its source");
            const size_t each = elements ? sizeof(CharInfoElement) : sizeof(CharInfo);
            const u64 room = c.request.b.empty() ? 0 : c.request.b[0].size / each;
            std::vector<CharInfoElement> list;
            if (f & kFromDatabase) for (const CharInfo& m : *own) list.push_back({m, 0});
            for (u32 i = 0; i < kDefaults && (f & kFromDefaults); ++i) list.push_back({Default(i), 1});
            const u32 have = static_cast<u32>(list.size()), n = static_cast<u32>(std::min<u64>(room, have));
            std::vector<u8> out(n * each);
            for (u32 i = 0; i < n; ++i) std::memcpy(out.data() + i * each, &list[i], each);
            size_t w = 0;
            if (n && !c.WriteOutBuffer(0, out.data(), out.size(), &w)) return c.Gap("mii: Get: the buffer cannot be written");
            if (n < have) return Fail(c, MiiError(2)); // InvalidArgumentSize: not all of them fit
            c.Out<u32>(n);
            return kReplied;
        };
    };
    s->On(3, get(true)).On(4, get(false));
    s->On(5, [own](CmifContext& c) { // UpdateLatest: the current version of a character the game kept
        CharInfo m;
        u32 f = 0;
        if (!c.In(0, m) || !c.In(sizeof m, f)) return c.Gap("mii: UpdateLatest without its character");
        if (!Valid(m)) return Fail(c, MiiError(kInvalidCharInfo));
        std::vector<CharInfo> list;
        if (f & kFromDatabase) list = *own;
        for (u32 i = 0; i < kDefaults && (f & kFromDefaults); ++i) list.push_back(Default(i));
        for (const CharInfo& d : list) {
            if (d.id != m.id) continue;
            if (std::memcmp(&d, &m, sizeof m) == 0) return Fail(c, MiiError(kNotUpdated));
            c.Out(d);
            return kReplied;
        }
        return Fail(c, MiiError(kNotFound));
    });
    s->On(6, [](CmifContext& c) {
        u32 age = 0, gender = 0, race = 0;
        if (!c.In(0, age) || !c.In(4, gender) || !c.In(8, race)) return c.Gap("mii: BuildRandom without its arguments");
        if (age > 3 || gender > 2 || race > 3) return Fail(c, MiiError(kInvalidArgument));
        c.Out(Random(age, gender, race));
        return kReplied;
    });
    s->On(7, [](CmifContext& c) {
        u32 i = 0;
        if (!c.In(0, i)) return c.Gap("mii: BuildDefault without its index");
        if (i >= kDefaults) return Fail(c, MiiError(kInvalidArgument));
        c.Out(Default(i));
        return kReplied;
    });
    auto index_of = [own](const std::array<u8, 16>& id) { for (size_t i = 0; i < own->size(); ++i) if ((*own)[i].id == id) return static_cast<i32>(i); return -1; };
    s->On(11, [index_of](CmifContext& c) { std::array<u8, 16> id; if (!c.In(0, id)) return c.Gap("mii: FindIndex without its id"); c.Out<i32>(index_of(id)); return kReplied; });
    s->On(21, [index_of](CmifContext& c) { // GetIndex
        CharInfo m;
        if (!c.In(0, m)) return c.Gap("mii: GetIndex without its character");
        if (!Valid(m)) return Fail(c, MiiError(kInvalidCharInfo));
        const i32 i = index_of(m.id);
        if (i < 0) return Fail(c, MiiError(kNotFound));
        c.Out<i32>(i);
        return kReplied;
    });
    s->On(22, [](CmifContext& c) { u32 v; return c.In(0, v) ? kReplied : c.Gap("mii: SetInterfaceVersion without its version"); });
    auto refuse = [](u32 d) { return [d](CmifContext& c) { return Fail(c, MiiError(d)); }; };
    if (!system) for (u32 cmd : {10u, 12u, 13u, 14u, 20u}) s->On(cmd, refuse(kPermissionDenied)); // the Mii editor's commands
    for (u32 cmd : {15u, 16u, 17u}) s->On(cmd, refuse(kTestModeOnly));
    return s;
}

// ---- irs ----
constexpr size_t kIrsShared = 0x8000, kIrsCamera = 0xE30, kIrsAruids = 9 * kIrsCamera;
constexpr u32 kCameraUnsupported = 1;
struct IrsState {
    std::shared_ptr<kernel::SharedMemory> shm = std::make_shared<kernel::SharedMemory>();
    void Put32(size_t at, u32 v) { std::memcpy(shm->block->data() + at, &v, 4); }
    void Activate(u64 aruid, bool on) { // the program's entry: its id, and that it is in the foreground
        std::memcpy(shm->block->data() + kIrsAruids, &aruid, 8);
        Put32(kIrsAruids + 8, on ? 1 : 0);
    }
};
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeMii(bool system, std::shared_ptr<HostConfig> cfg) {
    auto own = std::make_shared<const std::vector<CharInfo>>(ReadDatabase(cfg->mii_database));
    auto s = std::make_shared<TableService>(system ? "mii:e" : "mii:u");
    s->On(0, [system, own](CmifContext& c) { u32 key; if (!c.In(0, key)) return c.Gap("mii: GetDatabaseService without its key"); c.out_objects.push_back(MakeDatabase(system, own)); return kReplied; });
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeIrs() {
    auto st = std::make_shared<IrsState>();
    st->shm->block = std::make_shared<mem::MemoryBlock>(kIrsShared);
    st->shm->user_perm = mem::PermR;
    for (size_t i = 0; i < 9; ++i) st->Put32(i * kIrsCamera, kCameraUnsupported);
    auto s = std::make_shared<TableService>("irs");
    auto activate = [st](size_t at, bool on) {
        return [=](CmifContext& c) { u64 aruid = 0; if (!c.In(at, aruid)) return c.Gap("irs: activation without its resource user id"); st->Activate(aruid, on); return kReplied; };
    };
    s->On(302, activate(0, true)).On(303, activate(0, false)).On(319, activate(8, true));
    s->On(304, [st](CmifContext& c) { c.out_copy.push_back(st->shm); return kReplied; });
    s->On(311, [](CmifContext& c) { // GetNpadIrCameraHandle: the player's number, handheld is the ninth
        u32 id = 0;
        if (!c.In(0, id)) return c.Gap("irs: GetNpadIrCameraHandle without its controller");
        if (id > 7 && id != 0x10 && id != 0x20) return Fail(c, kernel::Result{202, 709}); // hid's InvalidNpadId
        c.Out<u32>(id == 0x20 ? 8 : id == 0x10 ? 9 : id);
        return kReplied;
    });
    for (u32 cmd : {305u, 313u, 315u, 318u}) s->On(cmd, Ack()); // stop, suspend, function level, stop asynchronously: nothing is running
    for (u32 cmd : {306u, 307u, 308u, 309u, 310u, 312u, 314u, 316u, 317u}) // every use of a camera
        s->On(cmd, [](CmifContext& c) { return Fail(c, kernel::Result{205, 111}); });
    return s;
}

} // namespace nexus::horizon
