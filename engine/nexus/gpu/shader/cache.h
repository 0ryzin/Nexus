// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader cache. Original NEXUS code.
//
// A compiled shader is identified by everything its SPIR-V depends on:
//   - the guest program's bytes, exactly (the 80-byte header and the code up to the end of the
//     last instruction the control-flow analysis reached, rounded to a scheduling group);
//   - the stage and the StageInterface (vertex input and colour output types, bindings);
//   - the configuration: compiler version, denormal mode, and the device identity (driver and
//     device names and versions, as the renderer reports them).
// The key is a 64-bit hash of all that, but a hit also compares the stored guest bytes and
// interface, so a collision can only cost a miss, never a wrong shader.
//
// Persistence: one file per configuration. The file header holds the format version and the
// configuration; a file written by another compiler version, denormal mode or device is not
// loaded (invalidated, with the reason). Each entry carries a checksum; a corrupt or truncated
// entry stops the load and what follows it is discarded. Shaders the compiler refused are cached
// too (with their reason), so a game does not pay for the refusal again in the same version.
#pragma once

#include <array>
#include <condition_variable>
#include <deque>
#include <thread>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/patience.h"
#include "gpu/shader/opt.h"
#include "gpu/shader/spirv.h"

namespace nexus::gpu::shader {

// Made of the source of the shader compiler (cmake/shader_version.cmake): any change to it makes the saved shaders void.
extern const u32 kShaderCompilerVersion;

struct CompiledShader {
    SpirvStage stage = SpirvStage::Vertex;
    StageInterface iface;
    std::vector<u8> guest;   // header + code, as read from GPU memory
    std::vector<u32> spirv;  // empty when refused
    std::string error;       // why the program was refused (empty when compiled)
    // What the renderer must provide (from the translated program): the texture handles in binding
    // order with their image types, whether global memory is accessed, local memory per thread.
    std::vector<std::pair<u32, ir::TexBinding>> textures;
    std::vector<ir::ImageUse> images; // storage image uses, in the order of their records
    bool uses_global = false;
    u32 local_bytes = 0;
    u32 cbufs_used = 0;      // bit i: constant buffer slot i is read
    std::array<u32, 18> cbuf_bytes{}; // how far into each: a multiple of 16; 0x10000 when an offset is computed
    u32 input_slots = 0;     // bit i: generic input slot i is read (vertex: the vertex attributes)
    bool reads_instance_id = false; // a vertex program reads its instance id
    bool reads_vertex_id = false;  // a vertex program reads its vertex id: it has the push constant of spirv.h
    bool reads_front_face = false; // a pixel program reads the front-face input (a[0x3FC])
    bool writes_layer = false, writes_viewport = false; // vertex, evaluation and geometry programs (a[0x64], a[0x68])
    bool uses_float64 = false;
    bool uses_lanes = false, uses_shuffle = false, uses_quad = false; // subgroup features: lane masks (at most 32 lanes), shuffles, quad swaps
    bool uses_vote = false, interpolates_at_offset = false; // need device features (VOTE: subgroups; IPA at an offset)
    // Global memory: the constant-buffer base pointers the accesses were traced to (slot, offset of
    // the low word), why tracing failed (empty: every access traced), and whether the program writes.
    std::vector<std::pair<u32, u32>> global_bases;
    std::set<u32> array_handles;               // Program::array_handles
    std::vector<ir::HandleExpr> handle_exprs; // of texture and image handles with ir::kHandleExpr
    bool uses_pool = false;                    // textures of the renderer's pool (set 1)
    std::array<u32, kVaryingWords> generic_inputs{}, generic_outputs{}; // components read and written (StageInterface::missing_inputs)
    std::vector<u32> global_images;  // the image uses whose memory is accessed
    std::vector<std::pair<u32, u32>> global_hints; // SpirvResult::global_hints
    bool Records() const { return !images.empty() || !global_hints.empty(); } // it reads StageInterface::image_binding
    std::string global_unresolved;
    bool global_writes = false;
    std::set<std::pair<u32, u32>> global_written; // of global_bases: the ones stored through
    std::set<u32> global_images_written;          // of global_images
    bool global_stores_anywhere = false;          // a store was not traced
    bool Ok() const { return error.empty(); }
    u32 mesh_bytes = 0; // a mesh program: what its threads share (from its interface and header: MeshBytes)
    bool flat_inputs = false; // a pixel program reads an input flat (NoteFlatInputs)
    u64 cache_key = 0; // ShaderCache::Key of it (0: not from a cache)
};

// What a shader is made of, for a report: its size, loops, barriers, memory and images, and how often it has which
// instruction. Nothing of its code.
std::string Describe(const CompiledShader& s);

// Sets flat_inputs, from the header's interpolation modes and iface.flat_colors.
void NoteFlatInputs(CompiledShader& ps);

struct CacheConfig {
    u32 compiler_version = kShaderCompilerVersion;
    DenormMode denorm = DenormMode::Preserve;
    bool gather_nudge = false, wide_lanes = false, direct_images = false, texture_pool = false; // of StageInterface
    std::string device; // e.g. "llvmpipe (LLVM 22.1.2) driver 0x6802004"
};

// Compiles a graphics program (stage, guest bytes: header then code). Exposed for the tools and
// tests; the cache calls it on a miss.
// `program`: the translated program, for the interpreter, before it is optimised.
CompiledShader CompileGraphics(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, DenormMode denorm, ir::Program* program = nullptr);
// The registers whose values are outputs at exit (pixel shaders: colours, sample mask, depth).
ir::LiveAtExit LiveOutputs(const ir::Program& p);

class ShaderCache {
public:
    explicit ShaderCache(CacheConfig config = {}) : config_(std::move(config)) {}

    // The compiled shader for these bytes, from the cache or compiled now.
    std::shared_ptr<const CompiledShader> Get(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 code_hash = 0); // code_hash: HashCode(guest), if known
    static u64 HashCode(const std::vector<u8>& guest);
    // The same, but one that is not there yet is compiled by another thread: null, unless it is done within a moment, or within
    // what `patience` allows when `wait_a_little`. It is asked for again with the next such draw.
    std::shared_ptr<const CompiledShader> GetOrLater(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 code_hash, bool wait_a_little);
    bool background = false; // the setting "compile shaders in the background while playing" (what may do without its program is up to the caller)
    Patience patience;
    u64 left_out = 0;        // draws that did not wait for their program
    ~ShaderCache();
    // From now on the shader with this key (CompiledShader::cache_key) is given as a refused one: the graphics card was lost in it.
    // `key` was made by the compiler of `version`; `why` is what was known then.
    void Suspect(u64 key, u32 version, const std::string& why);
    u32 version() const { return config_.compiler_version; }

    // The one entry with this key; null if there is none, or more than one.
    std::shared_ptr<const CompiledShader> Find(u64 key) const {
        std::lock_guard<std::mutex> l(lock_);
        const auto [lo, hi] = entries_.equal_range(key);
        return lo != hi && std::next(lo) == hi ? lo->second : nullptr;
    }

    // Persistence. Load returns false (with the reason) when nothing could be used; entries
    // already in memory stay. Save writes every entry.
    bool Save(const std::string& path, std::string* error = nullptr) const;
    bool Load(const std::string& path, std::string* reason = nullptr, const std::function<void(u32 done, u32 total)>& progress = {});

    // A file of another compiler version or device: its programs are compiled again (by several threads), since a game is not to pay
    // for each new build while it is played. Their keys then and now, for the list of pipelines.
    const std::unordered_map<u64, u64>& carried() const { return carried_; }

    struct Stats { u64 hits = 0, compile_ns = 0, misses = 0, loaded = 0, rejected_files = 0, collisions = 0; };
    Stats stats() const { std::lock_guard<std::mutex> l(lock_); return stats_; }
    size_t size() const { std::lock_guard<std::mutex> l(lock_); return entries_.size(); }
    const CacheConfig& config() const { return config_; }

    static u64 Key(const CacheConfig& c, SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface);

private:
    std::shared_ptr<const CompiledShader> Find(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 code_hash);
    struct Suspected { u64 key; u32 version; std::string why; };
    std::vector<Suspected> suspects_; // filled before the game starts
    std::map<u64, std::shared_ptr<const CompiledShader>> judged_; // by this build's key: the refused one, or null
    CacheConfig config_;
    std::unordered_map<u64, u64> carried_;
    mutable std::mutex lock_;
    // one that another thread compiles
    struct Job { SpirvStage stage; std::vector<u8> guest; StageInterface iface; u64 code_hash; bool started = false, done = false; };
    std::shared_ptr<const CompiledShader> Make(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 quick, bool apart);
    std::shared_ptr<const CompiledShader> Look(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 quick, u64 code_hash); // under lock_
    void Help();
    std::map<u64, std::shared_ptr<Job>> pending_; // by Quick; under lock_, as the three below
    std::deque<std::shared_ptr<Job>> jobs_;
    bool stop_ = false;
    std::vector<std::thread> threads_;
    std::condition_variable work_, finished_;
    static u64 Quick(SpirvStage stage, u64 code_hash, const StageInterface& iface); // of this run only: Key is what the file has
    std::multimap<u64, std::shared_ptr<const CompiledShader>> entries_;                  // by Key
    struct Quicker { std::shared_ptr<const CompiledShader> shader; u64 same = 0; }; // same: the hash of a program that was compared with its bytes
    std::unordered_multimap<u64, Quicker> quick_;         // the same ones, by Quick: looked up at every draw
    Stats stats_;
};

} // namespace nexus::gpu::shader
