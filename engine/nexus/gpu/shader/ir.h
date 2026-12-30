// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader intermediate representation. Original NEXUS code.
//
// A program is a list of blocks (one per control-flow block, same order and offsets) holding
// instructions in SSA form within the block: every instruction defines at most one value, named
// by its index in Program::insts. Guest registers (R0..R254) and predicates (P0..P6) are not
// SSA: they are read and written with GetReg/SetReg and GetPred/SetPred, which the emitter maps
// to variables and the optimiser forwards and removes where data-flow analysis allows. RZ reads
// as zero and writes to it are dropped; PT reads as true.
#pragma once

#include <array>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "common/types.h"
#include "gpu/shader/cfg.h"
#include "gpu/shader/shader_header.h"

namespace nexus::gpu::shader::ir {

enum class Type : u8 { Void, U1, U32, F32, V4 }; // V4: four 32-bit components (texture results)

enum class Opcode : u16 {
    // values
    Imm,              // imm: the 32-bit pattern (U32, F32) or 0/1 (U1)
    // guest state
    GetReg, SetReg,   // imm: register index; SetReg args[0] = value (U32 or F32, stored as bits)
    GetPred, SetPred, // imm: predicate index
    GetCbuf,          // imm: buffer index (plus args[1], if any); args[0] = byte offset (U32). Reads the aligned 32 bits
                      // containing it (low two bits ignored); offsets of 0x10000 and above read 0.
    // stage inputs and outputs, by Maxwell attribute address (bytes; see docs/stage2/SHADERS.md)
    GetInput,         // imm: address; aux: InputMode. U32 (Raw) or F32 (the others). With one argument
                      // (geometry): the input of vertex args[0] of the primitive
    EmitVertex,       // geometry: the outputs written so far become a vertex; imm: stream
    EndPrimitive,     // geometry: the strip ends; imm: stream
    Barrier,          // tessellation control: all invocations of the patch reach it before any goes on
    SetOutput,        // imm: address; args[0] = value (U32 bits); aux InPatch: a patch attribute.
                      // With args[1] (tessellation control): the output of vertex args[1]
    // float (F32)
    FAdd, FMul, FFma, FMin, FMax, FNeg, FAbs, FSaturate, FRcp, FRsq, FLog2, FSqrt,
    FSin, FCos, FExp2, // radians; MUFU after RRO (see translate.cpp)
    FCmp,             // imm: Fcmp condition; result U1
    // integer (U32)
    IAdd, INeg, And, Or, Xor, Not, Shl, ShrU, ShrS,
    ICmp,             // imm: Icmp condition (bit 3: signed); result U1
    // more integer (U32)
    IMul,             // low 32 bits of the product
    Popc,             // number of set bits
    FindMsb,          // imm: 1 signed. Index of the highest bit that differs from the sign (signed) or is set; 0xFFFFFFFF if none
    // conversion and selection
    CvtSToF, CvtUToF, // 32-bit integer to float, rounded to nearest even
    CvtFToS, CvtFToU, // float to 32-bit integer, towards zero, saturating; NaN gives 0
    FRound,           // F32; imm: 0 to nearest even, 1 floor, 2 ceil, 3 towards zero
    BitcastToF32, BitcastToU32,
    Select,           // args: U1 condition, value if true, value if false
    // logic (U1)
    LAnd, LOr, LXor, LNot,
    // half precision, derivatives, wide multiply
    HalfToF32,        // F32 from the half in bits 15:0 (imm 0) or 31:16 (imm 1) of args[0] (U32); exact
    F32ToHalf,        // U32: the half nearest args[0] (ties to even) in bits 15:0, zero above
    FDeriv,           // F32; imm: 0 d/dx, 1 d/dy (fine: within the 2x2 pixel quad). Pixel shaders only
    IMulHi,           // U32: high 32 bits of the 64-bit product; imm: 1 both signed, 0 both unsigned
    // 64-bit values, as (low, high) pairs of U32 arguments. The result is 64 bits too (aux 1: its high word, else the
    // low one) or a 32-bit one. Shaders that use them need the device's 64-bit floats.
    Wide,             // U32; imm: WideOp
    WideCmp,          // U1: the double (args 0, 1) against the double (args 2, 3); imm: Fcmp condition
    // local memory (Program::local_bytes per thread, zero at the start) and special registers
    LoadLocal,        // U32: the word at byte address args[0] (low two bits ignored); outside: 0
    StoreLocal,       // args: byte address, value; outside the memory: dropped
    ImageParam,       // U32: word (imm & 15) of the record of storage image use imm >> 4 (Program::images, ImageWord)
    GetSpecial,       // U32: special register imm (S2R numbering; Program::specials lists them)
    // global memory: 64-bit guest GPU addresses as (low, high) U32 pairs; 32-bit words (low two
    // address bits ignored). Which guest ranges are mapped is the renderer's business (SPIR-V: a
    // translation table, docs); unmapped accesses are not defined.
    GlobalLoad,       // U32: args addr_lo, addr_hi
    GlobalStore,      // args addr_lo, addr_hi, value
    GlobalAtomic,     // U32 (the old value): args addr_lo, addr_hi, [comparand,] value; imm: GlobalAtomicOp
    // shared memory (compute: Program::shared_bytes per thread block, zero at the start): byte
    // addresses, 32-bit words (low two bits ignored); outside the memory: reads 0, writes dropped
    LoadShared,       // U32: the word at args[0]
    StoreShared,      // args: address, value
    SharedAtomic,     // U32 (the old value): args address, [comparand,] value; imm: GlobalAtomicOp
    // task and mesh programs: what a stage is given and what it hands on, as bytes (StageSpace); 32-bit words, or bytes with imm bit 2
    StageLoad,        // U32; imm: StageSpace; args[0] = byte address
    StageStore,       // imm: StageSpace; args: byte address, value
    MemoryBarrier,    // imm: 0 this thread block, 1 the device
    Ballot,           // U32: the mask of the threads that run together for which args[0] (U1) holds, a bit for each lane
    Shuffle,          // U32: args[0] of the thread in lane args[1]; imm 1..3: of the thread across the quad (1 horizontally, 2 vertically, 3 both)
    Vote,             // U1; imm: 0 all, 1 any, 2 equal, over the threads that run together, of args[0] (U1)
    // textures
    Tex,              // V4; imm: index into Program::tex (what and how); args as TexInfo describes
    TexComp,          // U32 bits of component imm of the V4 args[0]
};

// Texture operations (Opcode::Tex). The handle is the instruction's 13-bit texture index; which
// image and sampler it names is the renderer's business (texture constant buffer, TIC and TSC).
enum class TexDim : u8 { D1, D2, D3, Cube };
enum class TexKind : u8 {
    Sample,    // filtered, normalised float coordinates; result: four floats
    Fetch,     // one texel, integer coordinates and level; result: four floats
    Gather,    // the gather_comp component of the 2x2 footprint; result: four floats
    QueryLod,  // the levels an implicit sample at the coordinates uses: the one read, the computed one (two floats)
    QuerySize, // width, height, depth or layers (integers, as many as the image has), levels in w
};
enum class TexLod : u8 { Implicit, Zero, Bias, Explicit, Grad };
struct TexInfo {
    TexKind kind = TexKind::Sample;
    TexDim dim = TexDim::D2;
    bool array = false, shadow = false;
    bool half = false; // the program packs the results as halves (floats only)
    TexLod lod = TexLod::Implicit;
    u32 handle = 0;
    u8 gather_comp = 0;
    u8 mask = 0xF; // components the program reads (checked for QuerySize against the image)
    // Arguments: the coordinates first (F32 for Sample and Gather, U32 integers for Fetch; none for
    // QuerySize), then, where present, at these positions: the array layer (U32, low 16 bits), the
    // level or bias (F32; U32 integer for Fetch and QuerySize), the depth reference (F32).
    i8 array_arg = -1, lod_arg = -1, dref_arg = -1;
    // Texel offsets: one register, signed fields of 4 bits (x 3:0, y 7:4, z 11:8) or, for Gather,
    // 8 bits (x 7:0, y 15:8). Gradients (TexLod::Grad): d/dx and d/dy of each coordinate, in the
    // order dx0, dy0, dx1, dy1 (F32).
    i8 offset_arg = -1, grad_arg = -1;
    // A fetch from a multisampled image (TLD.MS): the sample index (U32). Such images have one level.
    bool ms = false;
    i8 ms_arg = -1;
    // Offsets known when translating (the register was set from a constant in the same block):
    // Vulkan allows non-constant offsets only on gathers. offset_arg is then -1.
    bool offset_const = false;
    u32 offset_value = 0;
    // The handle is in a register (.B): its value, until the translation's end finds where it was read from.
    u32 handle_value = ~0u;
    // An array of textures: `count` handles (Program::handle_exprs) from `handle` on, one of which has the value of
    // the argument select_arg. (The value the program read tells which; elements that are equal are the same texture.)
    i8 select_arg = -1;
    u32 count = 0;
    // QuerySize of an image the program does not sample: answered from this storage image record.
    int image = -1;
    bool pool() const { return (handle & 0xF0000000u) == kPoolBit; }
    static constexpr u32 kPoolBit = 0x20000000u; // (kHandlePool)
};
inline u32 TexCoords(TexDim d) { return d == TexDim::D1 ? 1 : d == TexDim::D2 ? 2 : 3; }
// How the program uses one texture handle (the image type it needs).
struct TexBinding {
    TexDim dim = TexDim::D2;
    bool array = false, shadow = false, ms = false;
};
constexpr u32 PoolKind(TexDim d, bool array, bool shadow) { return static_cast<u32>(d) | u32{array} << 2 | u32{shadow} << 3; }
constexpr TexBinding PoolBinding(u32 kind) { return {static_cast<TexDim>(kind & 3), (kind >> 2 & 1) != 0, (kind >> 3 & 1) != 0, false}; }
constexpr u32 kPoolSlots = 4096, kPoolEntries = 1u << 14, kPoolKinds = 16, kPoolMisses = 64; // textures, places of the table (two words each), and for each kind the handles that were not there
constexpr u32 kPoolNone = 0xFFFF; // a slot: the handle names nothing that can be read
struct PoolPlaces { u32 first, second, miss; }; // where a handle is in the table: one of two places
constexpr PoolPlaces PoolPlacesOf(u32 handle, u32 kind) {
    const u32 h = (handle + kind * 0x9E3779B9u) * 0x85EBCA6Bu;
    return {h >> 18, (h ^ h >> 15) * 0xC2B2AE35u >> 18, kind * kPoolMisses + (h >> 26)};
}
constexpr u32 PoolWord(u32 kind, u32 slot) { return 0x80000000u | kind << 16 | slot; } // the second word of a place
// Program::specials numbers for PIXLD's results (S2R's registers are below 0x100)
// ---- storage images (SULD, SUST, SUATOM, SURED) ----
// They are translated to global memory accesses: the texel's address is computed in the program from
// the image's memory layout, so a store lands in guest memory in the image's own layout, whatever the
// image's format, and an access of another size, an atomic or another program sees it. Each use has a
// record of kImageWords words, which the renderer fills from the texture header (gpu/vk/images.h).
enum ImageWord : u32 {
    ImgAddrLo, ImgAddrHi,      // the first level the header's view shows, layer 0
    ImgWidth, ImgHeight,       // in elements (texels; compressed blocks)
    ImgLayers,                 // slices of a 3D image, else array layers (6 for each cube)
    ImgBlockHeight, ImgBlockDepth, // log2 GOBs (block-linear images)
    ImgStride,                 // GOBs in a row of blocks; pitch images: bytes in a row
    ImgSliceBytes,             // 3D: the bytes of one layer of blocks
    ImgLayerBytes,             // arrays: from one layer to the next
    ImgQueryWidth, ImgQueryHeight, ImgQueryDepth, ImgQueryLevels, // the header's own size (TXQ)
    kImageWords = 16
};
// What is compiled in of an image (StageInterface::image_shape): bits 6:0 the header's COMPONENTS,
// 9:7 its data type (as R_DATA_TYPE), 10 not block-linear, 11 set when known.
constexpr u32 kShapeLinear = 1u << 10, kShapeKnown = 1u << 11;
struct ImageUse {
    u32 handle = 0;                 // as for textures
    u32 handle_value = ~0u;         // while translating: the value of a handle in a register
    TexDim dim = TexDim::D2;        // D1, D2, D3
    bool array = false, buffer = false;
    bool typed = false;             // converted from or to the image's format (.P)
    bool query = false;             // only its size is asked for
    bool operator==(const ImageUse&) const = default;
};
// Texture handles: a word index into the constant buffer that SET_BINDLESS_TEXTURE selects or, with
// this bit, the constant buffer word a program read the handle from (slot in bits 20:16, word index
// in bits 13:0).
constexpr u32 kHandleInCbuf = 0x80000000u;
// Handles put together from several constant buffer words (a texture's and a sampler's, by engines that keep them
// apart): the handle is an index into Program::handle_exprs.
constexpr u32 kHandleExpr = 0x40000000u;
// A handle that a program takes from anywhere (a table of materials in memory, by a number that each vertex brings): the texture is
// one of a pool that the renderer keeps (gpu/vk/texture_pool.h). The kind of image is in the low bits (PoolKind).
constexpr u32 kHandlePool = 0x20000000u;
// The same handle used as an image of another kind (with and without a depth comparison, say): a texture of its own to the
// program, with a number from 1 in these bits; the renderer reads the same word for it.
constexpr u32 kHandleKind = 0x0F000000u, kHandleKindOne = 0x01000000u;
// One step of a value that the processor works out before the draw (draw_value.h): an operation on earlier steps' results.
struct ValueStep {
    Opcode op = Opcode::Imm;
    u32 imm = 0;
    std::array<u32, 3> args{};
    bool operator==(const ValueStep&) const = default;
};
struct HandleExpr { // the terms and the constant, combined with OR; or steps
    struct Term {
        u32 slot = 0, offset = 0;         // the constant buffer word
        u32 mask = ~0u;                   // applied first
        i32 shift = 0;                    // then left by this many bits (negative: right)
        u32 stride = 0;                   // bytes from one element of an array of handles to the next (while tracing; 0: not indexed)
        bool operator==(const Term&) const = default;
    };
    std::vector<Term> terms;
    u32 constant = 0;
    std::vector<ValueStep> steps; // not empty: the handle is their result, and nothing else here counts
    u32 count = 0; // elements an indexed term can reach at most, when the program bounds its index (0: not known)
    u32 index = 0; // while tracing: what the index comes from
    bool operator==(const HandleExpr&) const = default;
};
constexpr u32 kTextureArray = 32;    // elements of an array of textures whose length the program does not tell (NVN has 32 textures in a stage)
constexpr u32 CbufHandle(u32 slot, u32 offset) { return kHandleInCbuf | slot << 16 | (offset & 0xFFFF) >> 2; }
constexpr u32 kSpecialSampleId = 0x100, kSpecialCoverageMask = 0x101;

// In: word 0 is the group's number, a task program's payload begins at byte 16. Out: a task program's payload (the number of mesh
// groups at byte 4), or the attributes of a mesh program. Map: the number of primitives, and from byte 4 a byte for each of their corners.
enum StageSpace : u32 { StageIn = 0, StageOut = 1, StageMap = 2, StageBytes = 4 };
enum GlobalAtomicOp : u32 { AtomAdd = 0, AtomSMin, AtomUMin, AtomSMax, AtomUMax, AtomAnd, AtomOr, AtomXor, AtomExch,
                             AtomInc,  // old >= value ? 0 : old + 1
                             AtomDec,  // old == 0 or old > value ? value : old - 1
                             AtomFAdd, // F32 bits
                             AtomCas };// one more argument, before the value: written when it equals the old value

// How a stage input is read. Raw: the 32-bit value (vertex inputs; flat pixel inputs).
// Perspective: the perspective-correct interpolation of a pixel input. ScreenLinear: its
// screen-space linear interpolation. FragCoord: the pixel shader's position input (0x70..0x7c:
// x, y, z and 1/w). Centroid can be added to the interpolated modes.
enum InputMode : u32 { InRaw = 0, InPerspective = 1, InScreenLinear = 2, InFragCoord = 3, InCentroid = 0x10,
                       InOffset = 0x20, // with an argument: 16-bit x and y, 1/4096 of a pixel, from the pixel's centre
                       // tessellation: a per-patch attribute (its own address space), or (control
                       // shaders) an output read back
                       InPatch = 0x100, InOutput = 0x200 };
// Patch attributes are kept apart from per-vertex ones by this bit in Program::inputs/outputs keys
// and in the interpreter's maps.
constexpr u32 kPatchKey = 0x10000;

enum WideOp : u32 {
    W_FAdd, W_FMul, W_FFma, W_FMin, W_FMax,        // doubles; min and max of a NaN and a number: the number
    W_FRound0, W_FRound1, W_FRound2, W_FRound3,    // a double: to nearest even, floor, ceil, towards zero
    W_F32ToF64, W_S32ToF64, W_U32ToF64, W_S64ToF64, W_U64ToF64,
    W_F64ToF32, W_S64ToF32, W_U64ToF32,            // 32-bit results (float bits)
    W_F64ToS32, W_F64ToU32,                        // 32-bit results; towards zero, saturating, NaN gives 0
    W_F64ToS64, W_F64ToU64,                        // the same, 64 bits
};

// Float comparisons as Maxwell encodes them: the low three bits are the less / equal / greater
// relations, bit 3 adds "or unordered". 0 = false, 7 = ordered (num), 8 = unordered (nan), 15 = true.
enum Fcmp : u32 { F_False = 0, F_Lt = 1, F_Eq = 2, F_Le = 3, F_Gt = 4, F_Ne = 5, F_Ge = 6, F_Num = 7,
                  F_Nan = 8, F_Ltu = 9, F_Equ = 10, F_Leu = 11, F_Gtu = 12, F_Neu = 13, F_Geu = 14, F_True = 15 };
// Integer comparisons: the same three relation bits, plus kIcmpSigned.
enum Icmp : u32 { I_False = 0, I_Lt = 1, I_Eq = 2, I_Le = 3, I_Gt = 4, I_Ne = 5, I_Ge = 6, I_True = 7, kIcmpSigned = 8 };

struct Inst {
    Opcode op = Opcode::Imm;
    Type type = Type::Void;
    u32 imm = 0;
    u8 nargs = 0;
    std::array<u32, 9> args{};
    u32 aux = 0;          // second immediate (GetInput: InputMode; global memory: 1 + the storage image whose texel it is)
    bool guarded = false; // an instruction with an effect: done only when its last argument (U1) holds; its result is 0 otherwise
    u32 guest_offset = 0; // the Maxwell instruction it came from
};

struct Block {
    u32 begin = 0;                       // guest offset (as in the control-flow block)
    std::vector<u32> code;               // instruction (value) indices, in order
    shader::Block::End end = shader::Block::End::Exit;
    u32 target = 0, fallthrough = 0;     // guest offsets
    u32 cond = 0;                        // U1 value for the conditional ends (already includes any negation); Switch: the U32 value looked up
    std::vector<std::pair<u32, u32>> cases; // Switch: value, guest offset; other values go to `fallthrough` if has_fallthrough, else exit
    bool has_fallthrough = false;
};

// One instruction NEXUS cannot translate yet. A program with any of these is not run.
struct Unsupported {
    u32 offset;
    u64 word;
    std::string what;
};

// Predicates 8..11 hold the condition codes (.CC results): carry, zero, sign, overflow.
constexpr u32 kFlagCarry = 8, kFlagZero = 9, kFlagSign = 10, kFlagOverflow = 11, kUniformPred = 12, kPredicates = 20;
// Ampere: uniform registers UR0..UR62 are registers from kUniformReg, uniform predicates UP0..UP6 predicates from kUniformPred.
// (One value for each thread, as the program computes them: the compiler makes them only of what all threads have alike.)
constexpr u32 kUniformReg = 256, kRegisters = 320;

struct Program {
    std::vector<Inst> insts;
    std::vector<Block> blocks;
    std::vector<Unsupported> unsupported;
    // Behaviour that differs from the hardware in a documented, bounded way (for example
    // denormals not flushed where the shader asked for flush-to-zero). Reported with the program.
    std::vector<std::string> notes;
    std::array<bool, kRegisters> regs_used{};
    std::array<bool, kPredicates> preds_used{}; // 0..6 the guest's, then the condition codes
    std::array<bool, 18> cbufs_used{};
    // Graphics stages: the shader program header, and the attributes the program reads (with
    // their InputMode) and writes. Compute and test programs have no header.
    bool has_header = false;
    ShaderHeader header;
    std::map<u32, u32> inputs;   // address -> InputMode
    std::set<u32> outputs;       // addresses
    bool per_vertex_inputs = false; // geometry, tessellation: inputs read per vertex of the primitive or patch
    bool per_vertex_outputs = false; // tessellation control: outputs written per vertex of the patch
    // Pixel shaders: where each output is when the program exits (from the header): the
    // register of render target t's component c, of the sample mask (or -1).
    std::array<std::array<int, 4>, 8> color_reg{};
    int sample_mask_reg = -1;
    int depth_reg = -1; // pixel shaders writing depth: its register
    // Texture operations, and the handles used (binding order: ascending handle).
    u32 local_bytes = 0;        // local memory per thread
    u32 shared_bytes = 0;       // compute: shared memory per thread block
    bool uses_global = false;   // global memory accessed
    std::set<u32> specials;     // special registers read
    std::vector<TexInfo> tex;
    std::map<u32, TexBinding> textures;
    std::vector<ImageUse> images; // one entry for each storage image instruction
    std::set<u32> array_handles;          // textures that are elements of an array: one the program cannot use may never be read
    std::vector<HandleExpr> handle_exprs; // of handles with kHandleExpr
    bool uses_pool = false;               // a texture's handle has kHandlePool

    bool Translated() const { return unsupported.empty(); }
};

const char* OpcodeName(Opcode op);
// Text form of the program, one instruction per line: for tests and debugging.
std::string Dump(const Program& p);

} // namespace nexus::gpu::shader::ir
