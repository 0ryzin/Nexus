// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS SPIR-V generation (see spirv.h). Original NEXUS code.
#include "gpu/shader/spirv.h"
#include "gpu/shader/global_bases.h"
#include "gpu/shader/structure.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <map>
#include <set>
#include <unordered_map>

namespace nexus::gpu::shader {

namespace {

// SPIR-V numbers (specification, unified1 grammar)
enum SpvOp : u32 {
    OpDebugName = 5, OpExtension = 10, OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14, OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
    OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypeStruct = 30,
    OpTypePointer = 32, OpTypeFunction = 33, OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43, OpFunction = 54,
    OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72,
    OpConvertFToU = 109, OpConvertFToS = 110, OpConvertSToF = 111, OpConvertUToF = 112, OpIMul = 132, OpBitCount = 205,
    OpVectorExtractDynamic = 77, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpBitcast = 124, OpSNegate = 126, OpFNegate = 127, OpIAdd = 128, OpFAdd = 129, OpFMul = 133, OpFDiv = 136,
    OpIsNan = 156, OpFConvert = 115, OpLogicalNotEqual = 165, OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168, OpSelect = 169,
    OpIEqual = 170, OpINotEqual = 171, OpUGreaterThan = 172, OpSGreaterThan = 173, OpUGreaterThanEqual = 174,
    OpSGreaterThanEqual = 175, OpULessThan = 176, OpSLessThan = 177, OpULessThanEqual = 178, OpSLessThanEqual = 179,
    OpFOrdEqual = 180, OpFUnordEqual = 181, OpFOrdNotEqual = 182, OpFUnordNotEqual = 183, OpFOrdLessThan = 184,
    OpFUnordLessThan = 185, OpFOrdGreaterThan = 186, OpFUnordGreaterThan = 187, OpFOrdLessThanEqual = 188,
    OpFUnordLessThanEqual = 189, OpFOrdGreaterThanEqual = 190, OpFUnordGreaterThanEqual = 191, OpShiftRightLogical = 194,
    OpShiftRightArithmetic = 195, OpShiftLeftLogical = 196, OpBitwiseOr = 197, OpBitwiseXor = 198, OpBitwiseAnd = 199,
    OpNot = 200, OpPhi = 245, OpLoopMerge = 246, OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249, OpBranchConditional = 250,
    OpSwitch = 251, OpKill = 252, OpReturn = 253, OpUnreachable = 255,
    OpTypeImage = 25, OpTypeSampledImage = 27, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
    OpImageSampleDrefImplicitLod = 89, OpImageSampleDrefExplicitLod = 90, OpImageFetch = 95, OpImageGather = 96,
    OpImageDrefGather = 97, OpImage = 100, OpImageQuerySizeLod = 103, OpImageQuerySize = 104, OpImageQueryLod = 105, OpImageQueryLevels = 106,
    OpConstantComposite = 44, OpConstantNull = 46, OpFunctionParameter = 55, OpFunctionCall = 57, OpUConvert = 113, OpConvertUToPtr = 120, OpISub = 130,
    OpAtomicExchange = 229, OpAtomicIAdd = 234, OpAtomicSMin = 236, OpAtomicUMin = 237, OpAtomicSMax = 238, OpAtomicUMax = 239,
    OpAtomicAnd = 240, OpAtomicOr = 241, OpAtomicXor = 242, OpReturnValue = 254, OpEmitVertex = 218, OpFSub = 131, OpEndPrimitive = 219, OpControlBarrier = 224, OpMemoryBarrier = 225, OpAtomicLoad = 227, OpAtomicCompareExchange = 230, OpGroupNonUniformBallot = 339, OpGroupNonUniformShuffle = 345, OpGroupNonUniformQuadSwap = 366, OpGroupNonUniformAll = 334, OpGroupNonUniformAny = 335, OpGroupNonUniformAllEqual = 336, OpUMulExtended = 151, OpSMulExtended = 152, OpDPdx = 207, OpDPdy = 208, OpDPdxFine = 210, OpDPdyFine = 211,
};
enum : u32 { CapSampled1D = 43, CapSampledBuffer = 46, DimBuffer = 5, CapSampledCubeArray = 45, CapImageQuery = 50, CapImageGatherExtended = 25, ScUniformConstant = 0, ImgBias = 1, ImgLod = 2, ImgGrad = 4, ImgConstOffset = 0x8, ImgOffset = 0x10,
             BuiltInFragDepth = 22, ModeDepthReplacing = 12, BuiltInWorkgroupId = 26, BuiltInFrontFacing = 17, CapGeometry = 2, ModelGeometry = 3, ModeInvocations = 0, ModeInputPoints = 19,
             ModeInputLines = 20, ModeInputLinesAdjacency = 21, ModeTriangles = 22, ModeInputTrianglesAdjacency = 23, ModeOutputVertices = 26,
             ModeOutputPoints = 27, ModeOutputLineStrip = 28, ModeOutputTriangleStrip = 29, BuiltInPrimitiveId = 7, BuiltInInvocationId = 8, BuiltInPatchVertices = 14,
             BuiltInLayer = 9, BuiltInViewportIndex = 10, CapTessellation = 3, ModelTessControl = 1, ModelTessEval = 2,
             ModeSpacingEqual = 1, ModeVertexOrderCw = 4, ModeVertexOrderCcw = 5, ModePointMode = 10, CapMultiViewport = 57, CapGeometryPointSize = 24, CapTessellationPointSize = 23, CapShaderViewportIndexLayer = 5254, BuiltInPointCoord = 16, ModeQuads = 24, ModeIsolines = 25,
             BuiltInTessLevelOuter = 11, BuiltInTessLevelInner = 12, BuiltInTessCoord = 13, DecPatch = 15, ScopeWorkgroup = 2, ScopeInvocation = 4, ScopeDevice = 1, ScopeSubgroup = 3, CapGroupNonUniform = 61, CapGroupNonUniformVote = 62, CapGroupNonUniformBallot = 64, CapGroupNonUniformShuffle = 65, CapGroupNonUniformQuad = 68, BuiltInHelperInvocation = 23, BuiltInSubgroupLocalInvocationId = 41, CapInt64 = 11, CapFloat64 = 10, CapPhysicalStorageBufferAddresses = 5347,
             AddrPhysicalStorageBuffer64 = 5348, ScPhysicalStorageBuffer = 5349, MemAligned = 2, DecNonWritable = 24, BuiltInLocalInvocationId = 27, CapDerivativeControl = 51, GlslPackHalf2x16 = 58, GlslUnpackHalf2x16 = 62 };
enum : u32 { CapShader = 1, CapClipDistance = 32, ModelVertex = 0, ModelFragment = 4, ModeOriginUpperLeft = 7,
             ScInput = 1, ScOutput = 3, DecBuiltIn = 11, DecNoPerspective = 13, DecFlat = 14, DecCentroid = 16,
             DecLocation = 30, DecComponent = 31, BuiltInPosition = 0, BuiltInPointSize = 1, BuiltInClipDistance = 3,
             BuiltInFragCoord = 15, BuiltInSampleMask = 20, BuiltInSampleId = 18, CapSampleRateShading = 35, ImgSample = 0x40, BuiltInVertexIndex = 42, BuiltInInstanceIndex = 43, BuiltInBaseVertex = 4424, BuiltInBaseInstance = 4425, CapDrawParameters = 4427, CapDenormPreserve = 4464, CapDenormFlushToZero = 4465, CapSignedZeroInfNanPreserve = 4466,
             ModeDenormPreserve = 4459, ModeDenormFlushToZero = 4460, ModeSignedZeroInfNanPreserve = 4461, ModelGLCompute = 5, ModeLocalSize = 17, ScUniform = 2, ScWorkgroup = 4, ScPrivate = 6, ScFunction = 7, ScStorageBuffer = 12,
             DecBlock = 2, DecInvariant = 18, DecArrayStride = 6, DecNoContraction = 42, DecBinding = 33, DecDescriptorSet = 34, DecOffset = 35, DecIndex = 32, ScPushConstant = 9 };
enum : u32 { GlslUMinimum = 38, GlslSin = 13, GlslCos = 14, GlslExp2 = 29, GlslRoundEven = 2, GlslTrunc = 3, GlslFloor = 8, GlslCeil = 9, GlslFindSMsb = 74, GlslFindUMsb = 75, GlslLog2 = 30, GlslSqrt = 31, GlslInverseSqrt = 32, GlslFma = 50, GlslNMin = 79, GlslNMax = 80, GlslInterpolateAtCentroid = 76, GlslInterpolateAtOffset = 78, CapInterpolationFunction = 52, CapTransformFeedback = 53, ModeXfb = 11, DecXfbBuffer = 36, DecXfbStride = 37 };
enum : u32 { DecNonUniform = 5300, CapShaderNonUniform = 5301, CapSampledImageArrayNonUniformIndexing = 5307, OpCopyObject = 83 };
enum : u32 { CapMeshShading = 5283, ModelTask = 5364, ModelMesh = 5365, ModeOutputPrimitives = 5270, ModeOutputTriangles = 5298, ModeOutputLines = 5269, ScTaskPayload = 5402,
             BuiltInPointIndices = 5294, BuiltInLineIndices = 5295, BuiltInTriangleIndices = 5296, DecPerPrimitive = 5271, OpEmitMeshTasks = 5294, OpSetMeshOutputs = 5295, BuiltInLocalInvocationIndex = 29 };
constexpr u32 kMostTurns = 1u << 16, kMostTurnsCompute = 1u << 18;
constexpr u32 kExitPc = 0xFFFFFFFFu, kKillPc = 0xFFFFFFFEu;

class Module {
public:
    u32 Id() { return next_id_++; }
    u32 Bound() const { return next_id_; }
    static void Put(std::vector<u32>& s, u32 op, std::initializer_list<u32> operands) {
        s.push_back((static_cast<u32>(operands.size() + 1) << 16) | op);
        s.insert(s.end(), operands);
    }
    static void PutString(std::vector<u32>& s, u32 op, std::initializer_list<u32> before, const std::string& str, std::initializer_list<u32> after) {
        std::vector<u32> lit((str.size() + 4) / 4, 0);
        for (size_t k = 0; k < str.size(); ++k) lit[k / 4] |= static_cast<u32>(static_cast<unsigned char>(str[k])) << (8 * (k % 4));
        s.push_back((static_cast<u32>(before.size() + lit.size() + after.size() + 1) << 16) | op);
        s.insert(s.end(), before);
        s.insert(s.end(), lit.begin(), lit.end());
        s.insert(s.end(), after);
    }

    // types and constants, created once
    u32 Type(const std::vector<u32>& key, u32 op) {
        auto it = types_.find(key);
        if (it != types_.end()) return it->second;
        const u32 id = Id();
        // opcode word, result id, then the key's operands (key[0] is the opcode)
        globals.push_back((static_cast<u32>(key.size()) + 1) << 16 | op);
        globals.push_back(id);
        globals.insert(globals.end(), key.begin() + 1, key.end());
        types_[key] = id;
        return id;
    }
    u32 Void() { return plain_[kVoid] ? plain_[kVoid] : plain_[kVoid] = Type({OpTypeVoid}, OpTypeVoid); }
    u32 Bool() { return plain_[kBool] ? plain_[kBool] : plain_[kBool] = Type({OpTypeBool}, OpTypeBool); }
    u32 U32() { return plain_[kU32] ? plain_[kU32] : plain_[kU32] = Type({OpTypeInt, 32, 0}, OpTypeInt); }
    u32 F32() { return plain_[kF32] ? plain_[kF32] : plain_[kF32] = Type({OpTypeFloat, 32}, OpTypeFloat); }
    u32 I32() { return plain_[kI32] ? plain_[kI32] : plain_[kI32] = Type({OpTypeInt, 32, 1}, OpTypeInt); }
    u32 Vec(u32 elem, u32 n) { return Type({OpTypeVector, elem, n}, OpTypeVector); }
    u32 Ptr(u32 sc, u32 t) { return Type({OpTypePointer, sc, t}, OpTypePointer); }
    u32 Fn(u32 ret) { return Type({OpTypeFunction, ret}, OpTypeFunction); }
    u32 Fn1(u32 ret, u32 param) { return Type({OpTypeFunction, ret, param}, OpTypeFunction); }
    u32 F64() { return Type({OpTypeFloat, 64}, OpTypeFloat); }
    u32 I64() { return Type({OpTypeInt, 64, 1}, OpTypeInt); }
    u32 U64() { return Type({OpTypeInt, 64, 0}, OpTypeInt); }
    u32 Array(u32 elem, u32 n) { return Type({OpTypeArray, elem, ConstU(n)}, OpTypeArray); }
    u32 RuntimeArray(u32 elem) { return Type({OpTypeRuntimeArray, elem}, OpTypeRuntimeArray); }
    u32 Struct(std::initializer_list<u32> members, u32 tag) { // tag keeps structs with equal members apart
        std::vector<u32> key{OpTypeStruct};
        key.insert(key.end(), members);
        auto it = structs_.find({key, tag});
        if (it != structs_.end()) return it->second;
        const u32 id = Id();
        globals.push_back((static_cast<u32>(key.size()) + 1) << 16 | OpTypeStruct);
        globals.push_back(id);
        globals.insert(globals.end(), key.begin() + 1, key.end());
        structs_[{key, tag}] = id;
        return id;
    }
    u32 Const(u32 type, u32 bits) {
        auto it = consts_.find({type, bits});
        if (it != consts_.end()) return it->second;
        const u32 id = Id();
        Put(globals, OpConstant, {type, id, bits});
        consts_[{type, bits}] = id;
        return id;
    }
    u32 ConstU(u32 v) { return Const(U32(), v); }
    u32 ConstF(float f) { return Const(F32(), std::bit_cast<u32>(f)); }
    u32 ConstB(bool b) {
        u32& id = b ? true_ : false_;
        if (!id) { id = Id(); Put(globals, b ? OpConstantTrue : OpConstantFalse, {Bool(), id}); }
        return id;
    }

    std::vector<u32> header_ops, decorations, globals, body;

private:
    u32 next_id_ = 1;
    enum { kVoid, kBool, kU32, kF32, kI32, kPlain };
    u32 plain_[kPlain] = {}; // the types that nearly every instruction needs
    std::map<std::vector<u32>, u32> types_;
    std::map<std::pair<std::vector<u32>, u32>, u32> structs_;
    std::map<std::pair<u32, u32>, u32> consts_;
    u32 true_ = 0, false_ = 0;
};

class Emitter {
public:
    Emitter(const ir::Program& p, SpirvStage stage, DenormMode d, const StageInterface& iface) : p_(p), stage_(stage), denorm_(d), iface_(iface) {}

    SpirvResult Run() {
        SpirvResult r;
        for (size_t k = 0; k < p_.blocks.size(); ++k) block_index_[p_.blocks[k].begin] = static_cast<u32>(k);
        Module& m = m_;
        glsl_ = m.Id();
        main_ = m.Id();
        const u32 u32t = m.U32(), boolt = m.Bool();
        if (stage_ == SpirvStage::TestCompute) DeclareState();
        if (p_.shared_bytes) { // shared memory (Workgroup), exactly the declared size (SPIR-V 1.3: not in the interface).
            // Out-of-range stores and atomics are skipped by a branch and out-of-range loads give 0,
            // so a launch may declare all of the device's maxComputeSharedMemorySize.
            shared_words_ = (p_.shared_bytes + 3) / 4;
            shared_var_ = m.Id();
            m.Put(m.globals, OpVariable, {m.Ptr(ScWorkgroup, m.Array(u32t, shared_words_)), shared_var_, ScWorkgroup});
        }
        DeclareCbufs();
        DeclareTextures();
        DeclareImages();
        r.global_hints = hints_;
        for (auto [handle, b] : p_.textures)
            if (b.shadow && !iface_.texture_compare.count(handle) && !iface_.texture_absent.count(handle) && iface_.texture_kind.count(handle) && iface_.texture_kind.at(handle) != AttrType::Float) {
                r.error = "depth-compare sampling of an integer texture";
                return r;
            }
        for (const ir::TexInfo& t : p_.tex)
            if (t.half && !t.count && iface_.texture_kind.count(t.handle) && iface_.texture_kind.at(t.handle) != AttrType::Float) {
                r.error = "half-precision results from an integer texture";
                return r;
            }
        for (const ir::TexInfo& t : p_.tex)
            if (iface_.texture_buffer.count(t.handle) && (t.dim != ir::TexDim::D1 || t.array || (t.kind != ir::TexKind::Fetch && t.kind != ir::TexKind::QuerySize))) {
                r.error = "a texture buffer (handle " + std::to_string(t.handle) + ") used other than by a 1D fetch or a size query";
                return r;
            }
        DeclareSpecials();
        if (p_.uses_global) DeclareGlobal();
        if (stage_ == SpirvStage::Vertex && !DeclareVertex(r.error)) return r;
        if (stage_ == SpirvStage::Fragment && !DeclareFragment(r.error)) return r;
        if (stage_ == SpirvStage::Geometry && !DeclareGeometry(r.error)) return r;
        if ((stage_ == SpirvStage::TessControl || stage_ == SpirvStage::TessEval) && !DeclareTess(r.error)) return r;
        if (MeshOrTask() && !DeclareMesh(r.error)) return r;

        // function
        std::vector<u32>& b = m.body;
        const u32 program = MeshOrTask() ? m.Id() : main_; // (the end of such a program comes after all of its threads' ends: MeshMain)
        m.Put(b, OpFunction, {m.Void(), program, 0, m.Fn(m.Void())});
        const u32 entry = m.Id(), header = m.Id(), dispatch = m.Id(), sel_merge = m.Id(), cont = m.Id(), merge = m.Id(), def = m.Id();
        std::vector<u32> labels(p_.blocks.size());
        for (u32& l : labels) l = m.Id();
        m.Put(b, OpLabel, {entry});
        pc_var_ = m.Id();
        m.Put(b, OpVariable, {m.Ptr(ScFunction, u32t), pc_var_, ScFunction});
        if (p_.uses_global) {
            const auto told = [&](const auto& of) { return stage_ != SpirvStage::Fragment || untraced_.count(of.first); };
            if (iface_.direct_images && std::any_of(window_of_.begin(), window_of_.end(), told)) {
                missed_ = m.Id();
                m.Put(b, OpVariable, {m.Ptr(ScFunction, m.U64()), missed_, ScFunction});
            }
        }
        if (HasLoop(p_)) { turns_ = m.Id(); m.Put(b, OpVariable, {m.Ptr(ScFunction, u32t), turns_, ScFunction}); }
        for (u32 k = 0; k < ir::kRegisters; ++k)
            if (p_.regs_used[k]) { reg_var_[k] = m.Id(); m.Put(b, OpVariable, {m.Ptr(ScFunction, u32t), reg_var_[k], ScFunction}); }
        for (u32 k = 0; k < ir::kPredicates; ++k)
            if (k != 7 && p_.preds_used[k]) { pred_var_[k] = m.Id(); m.Put(b, OpVariable, {m.Ptr(ScFunction, boolt), pred_var_[k], ScFunction}); }
        if (p_.local_bytes) { // local memory, plus one word where out-of-range stores go
            local_words_ = (p_.local_bytes + 3) / 4;
            local_var_ = m.Id();
            const u32 arr = m.Array(u32t, local_words_ + 1);
            m.Put(b, OpVariable, {m.Ptr(ScFunction, arr), local_var_, ScFunction});
        }
        if (p_.shared_bytes) { // the result of a shared-memory atomic that may be skipped
            shared_tmp_ = m.Id();
            m.Put(b, OpVariable, {m.Ptr(ScFunction, u32t), shared_tmp_, ScFunction});
        }
        for (const ir::Inst& in : p_.insts) guard_tmp_ = guard_tmp_ || (in.guarded && in.type != ir::Type::Void);
        if (guard_tmp_) { // the result of a guarded instruction that may be skipped
            guard_tmp_ = m.Id();
            m.Put(b, OpVariable, {m.Ptr(ScFunction, u32t), guard_tmp_, ScFunction});
        }
        for (const ir::Inst& in : p_.insts) {
            const bool loop = (in.op == ir::Opcode::SharedAtomic || in.op == ir::Opcode::GlobalAtomic ) && in.imm >= ir::AtomInc && in.imm <= ir::AtomFAdd;
            if (!loop) continue;
            cas_tmp_ = m.Id();
            m.Put(b, OpVariable, {m.Ptr(ScFunction, u32t), cas_tmp_, ScFunction});
            break;
        }
        for (const ir::TexInfo& t : p_.tex)
            if (t.count || t.pool()) { // what the switch over an array of textures gives
                array_tmp_ = m.Id();
                m.Put(b, OpVariable, {m.Ptr(ScFunction, m.Vec(m.F32(), 4)), array_tmp_, ScFunction});
                break;
            }
        if (stage_ == SpirvStage::TestCompute) LoadState();
        else { // graphics: registers start at zero, predicates false (the hardware leaves them undefined)
            for (auto [k, var] : reg_var_) m.Put(b, OpStore, {var, m.ConstU(0)});
            for (auto [k, var] : pred_var_) m.Put(b, OpStore, {var, m.ConstB(false)});
            if (stage_ != SpirvStage::Geometry) for (auto [a, var] : mirror_) m.Put(b, OpStore, {var, m.ConstF(0.0f)});
        }
        if (stage_ == SpirvStage::TestCompute) // the condition codes are not part of the test's state
            for (auto [k, var] : pred_var_) if (k > 7) m.Put(b, OpStore, {var, m.ConstB(false)});
        if (stage_ == SpirvStage::Vertex || stage_ == SpirvStage::TessEval || stage_ == SpirvStage::Geometry) {
            // outputs that the program may leave unwritten (Vulkan: undefined): (0, 0, 0, 1), no clipping, layer 0
            const u32 zero = m.ConstF(0.0f), one = m.ConstF(1.0f), v4 = m.Vec(m.F32(), 4);
            if (position_) m.Put(b, OpStore, {position_, Op(OpCompositeConstruct, v4, {zero, zero, zero, one})});
            for (auto [addr, var] : out_var_) m.Put(b, OpStore, {var, addr % 16 == 12 ? one : zero});
            if (clip_var_) for (u32 k = 0; k < 8; ++k) m.Put(b, OpStore, {Op(OpAccessChain, m.Ptr(ScOutput, m.F32()), {clip_var_, m.ConstU(k)}), zero});
            if (point_size_) m.Put(b, OpStore, {point_size_, one});
            if (layer_) m.Put(b, OpStore, {layer_, m.Const(m.I32(), 0)});
            if (viewport_) m.Put(b, OpStore, {viewport_, m.Const(m.I32(), 0)});
        }
        if (local_var_) { // zero, as the interpreter starts it
            const u32 z = m.Id();
            m.Put(m.globals, OpConstantNull, {m.Array(u32t, local_words_ + 1), z});
            m.Put(b, OpStore, {local_var_, z});
        }
        m.Put(b, OpStore, {pc_var_, m.ConstU(0)});
        if (missed_) m.Put(b, OpStore, {missed_, Const64(0)});
        for (size_t k = 0; k < hints_.size(); ++k) {
            windows_.push_back({});
            Window& w = windows_.back();
            if (hints_[k].first == ~0u) continue;
            const u32 at = static_cast<u32>(p_.images.size()) * ir::kImageWords + static_cast<u32>(k) * kHintWords, u64t = m.U64();
            const auto word = [&](u32 n) { return Op(OpUConvert, u64t, {ImageWord(0, at + n)}); };
            const auto pair = [&](u32 n) { return Op(OpBitwiseOr, u64t, {word(n), Op(OpShiftLeftLogical, u64t, {word(n + 1), m.ConstU(32)})}); };
            w = {pair(0), word(2), pair(4)};
        }
        if (turns_) {
            m.Put(b, OpStore, {turns_, m.ConstU(0)});
        }
        const std::vector<ShapeEvent> shape = structured_ ? Structure(p_) : std::vector<ShapeEvent>{};
        if (!shape.empty()) {
            if (!Shaped(shape, r.error)) return r;
        } else {
        // a table of blocks: loop header and dispatch
        m.Put(b, OpBranch, {header});
        m.Put(b, OpLabel, {header});
        m.Put(b, OpLoopMerge, {merge, cont, 0});
        m.Put(b, OpBranch, {dispatch});
        m.Put(b, OpLabel, {dispatch});
        const u32 pcv = m.Id();
        m.Put(b, OpLoad, {u32t, pcv, pc_var_});
        m.Put(b, OpSelectionMerge, {sel_merge, 0});
        b.push_back(((3 + 2 * static_cast<u32>(p_.blocks.size())) << 16) | OpSwitch);
        b.push_back(pcv);
        b.push_back(def);
        for (u32 k = 0; k < p_.blocks.size(); ++k) { b.push_back(k); b.push_back(labels[k]); }
        for (u32 k = 0; k < p_.blocks.size(); ++k) {
            m.Put(b, OpLabel, {labels[k]});
            if (!Block(p_.blocks[k], r.error) || !NextBlock(p_.blocks[k], r.error)) return r;
            m.Put(b, OpBranch, {sel_merge});
        }
        m.Put(b, OpLabel, {def});
        m.Put(b, OpStore, {pc_var_, m.ConstU(kExitPc)});
        m.Put(b, OpBranch, {sel_merge});
        m.Put(b, OpLabel, {sel_merge});
        m.Put(b, OpBranch, {cont});
        m.Put(b, OpLabel, {cont});
        const u32 pc2 = m.Id();
        u32 done = m.Id();
        m.Put(b, OpLoad, {u32t, pc2, pc_var_});
        m.Put(b, OpUGreaterThanEqual, {boolt, done, pc2, m.ConstU(kKillPc)});
        if (turns_) done = Op(OpLogicalOr, boolt, {done, TooManyTurns()});
        m.Put(b, OpBranchConditional, {done, merge, header});
        m.Put(b, OpLabel, {merge});
        End();
        }
        if (shape.empty()) m.Put(b, OpReturn, {});
        m.Put(b, OpFunctionEnd, {});
        if (MeshOrTask()) MeshMain(program);

        // header section
        std::vector<u32>& h = m.header_ops;
        std::vector<u32> ext;
        m.Put(h, OpCapability, {CapShader});
        if (stage_ == SpirvStage::Geometry) m.Put(h, OpCapability, {CapGeometry});
        if (stage_ == SpirvStage::TessControl || stage_ == SpirvStage::TessEval) m.Put(h, OpCapability, {CapTessellation});
        if (clip_var_) m.Put(h, OpCapability, {CapClipDistance});
        for (u32 c : caps_) m.Put(h, OpCapability, {c});
        if (viewport_index_layer_) m.Put(h, OpCapability, {CapShaderViewportIndexLayer});
        const bool mesh_shading = MeshOrTask() || (stage_ == SpirvStage::Fragment && iface_.per_primitive != decltype(iface_.per_primitive){});
        if (mesh_shading) { m.Put(h, OpCapability, {CapMeshShading}); m.PutString(ext, OpExtension, {}, "SPV_EXT_mesh_shader", {}); }
        // Maxwell keeps denormals (unless an instruction says .FTZ), signed zeros, infinities and
        // NaNs; Vulkan leaves both to the implementation unless the module asks (float controls)
        if (denorm_ != DenormMode::Unspecified) m.Put(h, OpCapability, {denorm_ == DenormMode::Preserve ? CapDenormPreserve : CapDenormFlushToZero});
        m.Put(h, OpCapability, {CapSignedZeroInfNanPreserve});
        if (uses_wide_) m.Put(h, OpCapability, {CapFloat64});
        if (p_.uses_global || uses_wide_) m.Put(h, OpCapability, {CapInt64});
        if (p_.uses_global) {
            m.Put(h, OpCapability, {CapPhysicalStorageBufferAddresses});
        }
        m.PutString(h, OpExtension, {}, "SPV_KHR_float_controls", {});
        if (p_.uses_global) m.PutString(h, OpExtension, {}, "SPV_KHR_physical_storage_buffer", {});
        if (pool_table_) m.PutString(h, OpExtension, {}, "SPV_EXT_descriptor_indexing", {});
        h.insert(h.end(), ext.begin(), ext.end());
        if (viewport_index_layer_) m.PutString(h, OpExtension, {}, "SPV_EXT_shader_viewport_index_layer", {});
        m.PutString(h, OpExtInstImport, {glsl_}, "GLSL.std.450", {});
        m.Put(h, OpMemoryModel, {p_.uses_global ? AddrPhysicalStorageBuffer64 : 0u, 1});
        u32 model = ModelGLCompute;
        if (stage_ == SpirvStage::Vertex) model = ModelVertex;
        if (stage_ == SpirvStage::Fragment) model = ModelFragment;
        if (stage_ == SpirvStage::Geometry) model = ModelGeometry;
        if (stage_ == SpirvStage::TessControl) model = ModelTessControl;
        if (stage_ == SpirvStage::TessEval) model = ModelTessEval;
        if (stage_ == SpirvStage::Task) model = ModelTask;
        if (stage_ == SpirvStage::Mesh) model = ModelMesh;
        if (mesh_shading) { // SPIR-V 1.4: the entry point lists all variables
            interface_.clear();
            for (size_t k = 0; k < m.globals.size(); k += m.globals[k] >> 16) if ((m.globals[k] & 0xFFFF) == OpVariable) interface_.push_back(m.globals[k + 2]);
        }
        m.PutString(h, OpEntryPoint, {model, main_}, "main", {});
        AppendInterface(h); // SPIR-V 1.3: the entry point lists its Input and Output variables
        if (stage_ == SpirvStage::TestCompute) m.Put(h, OpExecutionMode, {main_, ModeLocalSize, 1, 1, 1});
        if (!iface_.feedback.empty() && (stage_ == SpirvStage::Vertex || stage_ == SpirvStage::TessEval || stage_ == SpirvStage::Geometry)) m.Put(h, OpExecutionMode, {main_, ModeXfb});
        if (stage_ == SpirvStage::Compute)
            m.Put(h, OpExecutionMode, {main_, ModeLocalSize, iface_.compute_block[0], iface_.compute_block[1], iface_.compute_block[2]});
        if (MeshOrTask()) m.Put(h, OpExecutionMode, {main_, ModeLocalSize, iface_.mesh.threads, 1, 1});
        if (stage_ == SpirvStage::Mesh) {
            m.Put(h, OpExecutionMode, {main_, ModeOutputVertices, iface_.mesh.vertices});
            m.Put(h, OpExecutionMode, {main_, ModeOutputPrimitives, iface_.mesh.primitives});
            m.Put(h, OpExecutionMode, {main_, iface_.mesh.corners == 1 ? u32{ModeOutputPoints} : iface_.mesh.corners == 2 ? u32{ModeOutputLines} : u32{ModeOutputTriangles}});
        }
        if (stage_ == SpirvStage::Fragment) m.Put(h, OpExecutionMode, {main_, ModeOriginUpperLeft});
        if (frag_depth_) m.Put(h, OpExecutionMode, {main_, ModeDepthReplacing});
        if (stage_ == SpirvStage::TessControl) m.Put(h, OpExecutionMode, {main_, ModeOutputVertices, p_.header.threads_per_input_primitive});
        if (stage_ == SpirvStage::TessEval) {
            m.Put(h, OpExecutionMode, {main_, iface_.tess_domain == 0 ? ModeIsolines : iface_.tess_domain == 2 ? ModeQuads : ModeTriangles});
            m.Put(h, OpExecutionMode, {main_, ModeSpacingEqual + std::min<u32>(iface_.tess_spacing, 2)});
            m.Put(h, OpExecutionMode, {main_, iface_.tess_cw ? ModeVertexOrderCw : ModeVertexOrderCcw});
            if (iface_.tess_points) m.Put(h, OpExecutionMode, {main_, ModePointMode});
        }
        if (stage_ == SpirvStage::Geometry) {
            const u32 nv = iface_.geometry_input_vertices;
            const bool through = PassesThrough();
            const u32 in_mode = nv == 1 ? ModeInputPoints : nv == 2 ? ModeInputLines : nv == 4 ? ModeInputLinesAdjacency : nv == 6 ? ModeInputTrianglesAdjacency : ModeTriangles;
            const OutputTopology ot = p_.header.output_topology;
            const u32 out_mode = through ? (nv == 1 ? ModeOutputPoints : nv == 2 || nv == 4 ? ModeOutputLineStrip : ModeOutputTriangleStrip) : ot == OutputTopology::PointList ? ModeOutputPoints : ot == OutputTopology::LineStrip ? ModeOutputLineStrip : ModeOutputTriangleStrip;
            m.Put(h, OpExecutionMode, {main_, in_mode});
            m.Put(h, OpExecutionMode, {main_, out_mode});
            m.Put(h, OpExecutionMode, {main_, ModeOutputVertices, through ? 3u : p_.header.max_output_vertex_count});
            m.Put(h, OpExecutionMode, {main_, ModeInvocations, through ? 1u : std::max<u32>(1, p_.header.threads_per_input_primitive)});
        }
        if (denorm_ != DenormMode::Unspecified)
            m.Put(h, OpExecutionMode, {main_, denorm_ == DenormMode::Preserve ? ModeDenormPreserve : ModeDenormFlushToZero, 32});
        m.Put(h, OpExecutionMode, {main_, ModeSignedZeroInfNanPreserve, 32});

        r.words = {0x07230203u, mesh_shading ? 0x00010400u : 0x00010300u, 0x4E580000u /* generator: NEXUS, unregistered */, m.Bound(), 0};
        for (auto* sec : {&m.header_ops, &m.decorations, &m.globals, &m.body}) r.words.insert(r.words.end(), sec->begin(), sec->end());
        return r;
    }

    // ---- the test compute interface ------------------------------------------------------------
    void DeclareState() {
        Module& m = m_;
        const u32 u32t = m.U32();
        const u32 regs_t = m.Array(u32t, 256), preds_t = m.Array(u32t, 8);
        const u32 state_t = m.Struct({regs_t, preds_t, u32t}, 0);
        state_var_ = m.Id();
        m.Put(m.decorations, OpDecorate, {regs_t, DecArrayStride, 4});
        m.Put(m.decorations, OpDecorate, {preds_t, DecArrayStride, 4});
        m.Put(m.decorations, OpDecorate, {state_t, DecBlock});
        m.Put(m.decorations, OpMemberDecorate, {state_t, 0, DecOffset, 0});
        m.Put(m.decorations, OpMemberDecorate, {state_t, 1, DecOffset, 1024});
        m.Put(m.decorations, OpMemberDecorate, {state_t, 2, DecOffset, 1056});
        m.Put(m.decorations, OpDecorate, {state_var_, DecDescriptorSet, 0});
        m.Put(m.decorations, OpDecorate, {state_var_, DecBinding, 0});
        m.Put(m.globals, OpVariable, {m.Ptr(ScStorageBuffer, state_t), state_var_, ScStorageBuffer});
    }
    void LoadState() {
        Module& m = m_;
        std::vector<u32>& b = m.body;
        const u32 u32t = m.U32(), boolt = m.Bool();
        for (auto [k, var] : reg_var_) {
            const u32 ptr = m.Id(), v = m.Id();
            m.Put(b, OpAccessChain, {m.Ptr(ScStorageBuffer, u32t), ptr, state_var_, m.ConstU(0), m.ConstU(k)});
            m.Put(b, OpLoad, {u32t, v, ptr});
            m.Put(b, OpStore, {var, v});
        }
        for (auto [k, var] : pred_var_) {
            const u32 ptr = m.Id(), v = m.Id(), t = m.Id();
            m.Put(b, OpAccessChain, {m.Ptr(ScStorageBuffer, u32t), ptr, state_var_, m.ConstU(1), m.ConstU(k)});
            m.Put(b, OpLoad, {u32t, v, ptr});
            m.Put(b, OpINotEqual, {boolt, t, v, m.ConstU(0)});
            m.Put(b, OpStore, {var, t});
        }
    }
    void StoreState() {
        Module& m = m_;
        std::vector<u32>& b = m.body;
        const u32 u32t = m.U32(), boolt = m.Bool();
        for (auto [k, var] : reg_var_) {
            const u32 ptr = m.Id(), v = m.Id();
            m.Put(b, OpLoad, {u32t, v, var});
            m.Put(b, OpAccessChain, {m.Ptr(ScStorageBuffer, u32t), ptr, state_var_, m.ConstU(0), m.ConstU(k)});
            m.Put(b, OpStore, {ptr, v});
        }
        for (auto [k, var] : pred_var_) {
            const u32 ptr = m.Id(), v = m.Id(), t = m.Id();
            m.Put(b, OpLoad, {boolt, v, var});
            m.Put(b, OpSelect, {u32t, t, v, m.ConstU(1), m.ConstU(0)});
            m.Put(b, OpAccessChain, {m.Ptr(ScStorageBuffer, u32t), ptr, state_var_, m.ConstU(1), m.ConstU(k)});
            m.Put(b, OpStore, {ptr, t});
        }
        const u32 pc3 = m.Id(), killed = m.Id(), res = m.Id(), ptr = m.Id();
        m.Put(b, OpLoad, {u32t, pc3, pc_var_});
        m.Put(b, OpIEqual, {boolt, killed, pc3, m.ConstU(kKillPc)});
        m.Put(b, OpSelect, {u32t, res, killed, m.ConstU(2), m.ConstU(1)});
        m.Put(b, OpAccessChain, {m.Ptr(ScStorageBuffer, u32t), ptr, state_var_, m.ConstU(2)});
        m.Put(b, OpStore, {ptr, res});
    }
    void DeclareCbufs() {
        Module& m = m_;
        for (u32 i = 0; i < p_.cbufs_used.size(); ++i) {
            if (!p_.cbufs_used[i]) continue;
            const u32 arr = m.Array(m.Vec(m.U32(), 4), 4096);
            const u32 st = m.Struct({arr}, 1 + i);
            const u32 var = m.Id();
            if (decorated_.insert(arr).second) m.Put(m.decorations, OpDecorate, {arr, DecArrayStride, 16}); // shared by all buffers
            m.Put(m.decorations, OpDecorate, {st, DecBlock});
            m.Put(m.decorations, OpMemberDecorate, {st, 0, DecOffset, 0});
            m.Put(m.decorations, OpDecorate, {var, DecDescriptorSet, 0});
            m.Put(m.decorations, OpDecorate, {var, DecBinding, CbufBinding(i)});
            m.Put(m.globals, OpVariable, {m.Ptr(ScUniform, st), var, ScUniform});
            cbuf_var_[i] = var;
        }
    }
    // Each texture handle the program uses: a combined image and sampler (set 0) at the texture
    // binding base plus its position among the handles (ascending).
    void DeclareTextures() {
        Module& m = m_;
        u32 index = 0;
        for (auto [handle, b] : p_.textures) {
            if (iface_.texture_absent.count(handle)) { ++index; continue; } // its number stays unused
            static const u32 dims[] = {0, 1, 2, 3}; // SPIR-V Dim: 1D, 2D, 3D, Cube
            const auto kind_it = iface_.texture_kind.find(handle);
            const AttrType kind = kind_it == iface_.texture_kind.end() ? AttrType::Float : kind_it->second;
            const u32 sampled_t = kind == AttrType::Sint ? m.I32() : kind == AttrType::Uint ? m.U32() : m.F32();
            if (iface_.texture_buffer.count(handle)) { // a uniform texel buffer: an image without a sampler
                const u32 buf = m.Type({OpTypeImage, sampled_t, DimBuffer, 0, 0, 0, 1, 0}, OpTypeImage);
                const u32 var = m.Id();
                m.Put(m.decorations, OpDecorate, {var, DecDescriptorSet, 0});
                m.Put(m.decorations, OpDecorate, {var, DecBinding, (stage_ == SpirvStage::TestCompute ? 19u : iface_.texture_binding_base) + index++});
                m.Put(m.globals, OpVariable, {m.Ptr(ScUniformConstant, buf), var, ScUniformConstant});
                tex_var_[handle] = {var, buf, 0, sampled_t, kind != AttrType::Float};
                caps_.insert(CapSampledBuffer);
                caps_.insert(CapImageQuery);
                continue;
            }
            const u32 img = m.Type({OpTypeImage, sampled_t, dims[static_cast<int>(b.dim)], b.shadow && !iface_.texture_compare.count(handle) ? 1u : 0u, b.array ? 1u : 0u, b.ms ? 1u : 0u, 1, 0}, OpTypeImage);
            const u32 sampled = m.Type({OpTypeSampledImage, img}, OpTypeSampledImage);
            const u32 var = m.Id();
            m.Put(m.decorations, OpDecorate, {var, DecDescriptorSet, 0});
            m.Put(m.decorations, OpDecorate, {var, DecBinding, (stage_ == SpirvStage::TestCompute ? 19u : iface_.texture_binding_base) + index++});
            m.Put(m.globals, OpVariable, {m.Ptr(ScUniformConstant, sampled), var, ScUniformConstant});
            tex_var_[handle] = {var, img, sampled, sampled_t, kind != AttrType::Float};
            if (b.dim == ir::TexDim::D1) caps_.insert(CapSampled1D);
            if (b.dim == ir::TexDim::Cube && b.array) caps_.insert(CapSampledCubeArray);
        }
        for (const ir::TexInfo& t : p_.tex) if (t.kind == ir::TexKind::QuerySize || t.kind == ir::TexKind::QueryLod) caps_.insert(CapImageQuery);
        // The pool (set 1): its images, a variable for each kind that is read; the table from handles to them; where handles are left
        // that are not in it.
        for (const ir::TexInfo& t : p_.tex) {
            if (!t.pool() || tex_var_.count(t.handle)) continue;
            const ir::TexBinding b = ir::PoolBinding(t.handle & 15);
            const u32 img = m.Type({OpTypeImage, m.F32(), static_cast<u32>(b.dim), u32{b.shadow}, u32{b.array}, 0, 1, 0}, OpTypeImage);
            const u32 sampled = m.Type({OpTypeSampledImage, img}, OpTypeSampledImage), array = m.Array(sampled, ir::kPoolSlots), var = m.Id();
            m.Put(m.decorations, OpDecorate, {var, DecDescriptorSet, 1});
            m.Put(m.decorations, OpDecorate, {var, DecBinding, 0});
            m.Put(m.globals, OpVariable, {m.Ptr(ScUniformConstant, array), var, ScUniformConstant});
            tex_var_[t.handle] = {var, img, sampled, m.F32(), false};
            caps_.insert(CapShaderNonUniform);
            caps_.insert(CapSampledImageArrayNonUniformIndexing);
            if (b.dim == ir::TexDim::D1) caps_.insert(CapSampled1D);
            if (b.dim == ir::TexDim::Cube && b.array) caps_.insert(CapSampledCubeArray);
            if (pool_table_) continue;
            for (u32 k = 0; k < 2; ++k) {
                const u32 arr = m.RuntimeArray(m.U32()), st = m.Struct({arr}, 0x504F0000 + k), v = m.Id();
                if (decorated_.insert(arr).second) m.Put(m.decorations, OpDecorate, {arr, DecArrayStride, 4});
                m.Put(m.decorations, OpDecorate, {st, DecBlock});
                m.Put(m.decorations, OpMemberDecorate, {st, 0, DecOffset, 0});
                if (!k) m.Put(m.decorations, OpMemberDecorate, {st, 0, DecNonWritable});
                m.Put(m.decorations, OpDecorate, {v, DecDescriptorSet, 1});
                m.Put(m.decorations, OpDecorate, {v, DecBinding, 1 + k});
                m.Put(m.globals, OpVariable, {m.Ptr(ScStorageBuffer, st), v, ScStorageBuffer});
                (k ? pool_misses_ : pool_table_) = v;
            }
        }
    }
    u32 Vector(u32 scalar, const std::vector<u32>& c) {
        if (c.size() == 1) return c[0];
        const u32 id = m_.Id();
        std::vector<u32>& b = m_.body;
        b.push_back((static_cast<u32>(c.size()) + 3) << 16 | OpCompositeConstruct);
        b.push_back(m_.Vec(scalar, static_cast<u32>(c.size())));
        b.push_back(id);
        b.insert(b.end(), c.begin(), c.end());
        return id;
    }
    u32 OpV(u32 op, u32 type, const std::vector<u32>& args) {
        const u32 id = m_.Id();
        std::vector<u32>& b = m_.body;
        b.push_back((static_cast<u32>(args.size()) + 3) << 16 | op);
        b.push_back(type);
        b.push_back(id);
        b.insert(b.end(), args.begin(), args.end());
        return id;
    }
    // A fetch from (or size query of) a texel buffer. An index past the end gives zeros before the
    // header's sources are applied, by an explicit check: Vulkan leaves it undefined, and what the
    // GPU returns is not confirmed.
    u32 BufferFetch(const ir::TexInfo& t, const ir::Inst& in, u32 var, u32 img_t, u32 comp_t, bool integer) {
        Module& m = m_;
        const u32 ft = m.F32(), it = m.I32(), ut = m.U32(), v4f = m.Vec(ft, 4);
        const u32 img = Op(OpLoad, img_t, {var});
        const u32 size = Op(OpImageQuerySize, it, {img});
        if (t.kind == ir::TexKind::QuerySize) {
            const u32 zero = Op(OpBitcast, ft, {m.Const(it, 0)});
            return Op(OpCompositeConstruct, v4f, {Op(OpBitcast, ft, {size}), zero, zero, Op(OpBitcast, ft, {m.Const(it, 1)})});
        }
        u32 at = Op(OpBitcast, it, {val_.at(in.args[0])});
        if (t.offset_const) at = Op(OpIAdd, it, {at, m.Const(it, static_cast<u32>(static_cast<i32>(t.offset_value << 28) >> 28))});
        else if (t.offset_arg >= 0) {
            const u32 up = Op(OpShiftLeftLogical, ut, {val_.at(in.args[t.offset_arg]), m.ConstU(28)});
            at = Op(OpIAdd, it, {at, Op(OpShiftRightArithmetic, it, {Op(OpBitcast, it, {up}), m.ConstU(28)})});
        }
        const u32 inside = Op(OpULessThan, m.Bool(), {Op(OpBitcast, ut, {at}), Op(OpBitcast, ut, {size})});
        const u32 safe = Op(OpSelect, it, {inside, at, m.Const(it, 0)});
        const u32 texel = OpV(OpImageFetch, m.Vec(comp_t, 4), {img, safe});
        const u32 sources = iface_.texture_buffer.at(t.handle);
        u32 out[4];
        for (u32 k = 0; k < 4; ++k) {
            const u32 s = (sources >> (3 * k)) & 7;
            if (s >= 2 && s <= 5) {
                u32 c = Op(OpCompositeExtract, comp_t, {texel, s - 2});
                if (integer) c = Op(OpBitcast, ft, {c});
                out[k] = Op(OpSelect, ft, {inside, c, m.ConstF(0.0f)});
            } else if (s >= 6) out[k] = integer ? Op(OpBitcast, ft, {m.ConstU(1)}) : m.ConstF(1.0f);
            else out[k] = m.ConstF(0.0f);
        }
        return Op(OpCompositeConstruct, v4f, {out[0], out[1], out[2], out[3]});
    }
    // A texture operation: a vec4 of floats (or, for size queries, of integer bits as floats).
    u32 Texture(const ir::Inst& in) {
        const ir::TexInfo& t = p_.tex.at(in.imm);
        if (!t.count && !t.pool()) return Texture(in, t);
        // One of an array: the element whose handle has the value the program read, by a switch, as each may be of
        // another component type. A sample's level is found before it: elements may differ between the pixels of a quad.
        Module& m = m_;
        const u32 ft = m.F32(), v4f = m.Vec(ft, 4), ut = m.U32();
        ir::TexInfo one = t;
        one.count = 0;
        ir::Inst with = in;
        if (stage_ == SpirvStage::Fragment && t.kind == ir::TexKind::Sample && (t.lod == ir::TexLod::Implicit || t.lod == ir::TexLod::Bias)) {
            const u32 nc = ir::TexCoords(t.dim);
            const u32 scale = t.lod == ir::TexLod::Bias ? Ext(GlslExp2, ft, {val_.at(in.args[t.lod_arg])}) : 0;
            one.lod = ir::TexLod::Grad;
            array_grads_.clear();
            for (u32 k = 0; k < nc; ++k)
                for (u32 op : {OpDPdx, OpDPdy}) {
                    const u32 d = Op(op, ft, {val_.at(in.args[k])});
                    array_grads_.push_back(scale ? Op(OpFMul, ft, {d, scale}) : d);
                }
        }
        if (t.pool()) return PoolTexture(with, one, val_.at(in.args[t.select_arg]));
        std::vector<u32> there; // the elements that can be read
        for (u32 k = 0; k < t.count; ++k) if (!iface_.texture_absent.count(t.handle + k)) there.push_back(k);
        const u32 none = m.ConstF(0.0f);
        const u32 zero = Op(OpCompositeConstruct, v4f, {none, none, none, none});
        if (there.empty()) { array_grads_.clear(); return zero; }
        u32 which = m.ConstU(t.count);
        for (auto k = there.rbegin(); k != there.rend(); ++k) {
            const ir::HandleExpr& x = p_.handle_exprs.at((t.handle & ~ir::kHandleExpr) + *k);
            u32 w = m.ConstU(x.constant);
            for (const auto& term : x.terms) {
                u32 c = ConstantWord(term.slot, m.ConstU(term.offset));
                if (term.mask != ~0u) c = Op(OpBitwiseAnd, ut, {c, m.ConstU(term.mask)});
                if (term.shift) c = Op(term.shift > 0 ? OpShiftLeftLogical : OpShiftRightLogical, ut, {c, m.ConstU(static_cast<u32>(term.shift > 0 ? term.shift : -term.shift))});
                w = Op(OpBitwiseOr, ut, {w, c});
            }
            which = Op(OpSelect, ut, {Op(OpIEqual, m.Bool(), {w, val_.at(in.args[t.select_arg])}), m.ConstU(*k), which});
        }
        std::vector<u32>& b = m.body;
        const u32 result = array_tmp_, merge = m.Id(), other = m.Id();
        m.Put(b, OpStore, {result, zero});
        m.Put(b, OpSelectionMerge, {merge, 0});
        std::vector<u32> sw{which, other}, labels;
        for (u32 k : there) { labels.push_back(m.Id()); sw.push_back(k); sw.push_back(labels.back()); }
        b.push_back((static_cast<u32>(sw.size()) + 1) << 16 | OpSwitch);
        b.insert(b.end(), sw.begin(), sw.end());
        for (size_t i = 0; i < there.size(); ++i) {
            m.Put(b, OpLabel, {labels[i]});
            one.handle = t.handle + there[i];
            m.Put(b, OpStore, {result, Texture(with, one)});
            m.Put(b, OpBranch, {merge});
        }
        m.Put(b, OpLabel, {other});
        m.Put(b, OpBranch, {merge});
        m.Put(b, OpLabel, {merge});
        array_grads_.clear();
        return Op(OpLoad, v4f, {result});
    }
    // One of the pool: the handle's place in the table gives its number there. A handle that is not in the table is left behind for the
    // renderer, which has the texture ready a picture or two later; until then it reads as zeros.
    u32 PoolTexture(const ir::Inst& in, const ir::TexInfo& t, u32 handle) {
        Module& m = m_;
        std::vector<u32>& b = m.body;
        const u32 ut = m.U32(), bt = m.Bool(), ft = m.F32(), v4f = m.Vec(ft, 4), kind = t.handle & 15, none = m.ConstF(0.0f);
        const auto word = [&](u32 at) { return Op(OpLoad, ut, {Op(OpAccessChain, m.Ptr(ScStorageBuffer, ut), {pool_table_, m.ConstU(0), at})}); };
        const u32 h = Op(OpIMul, ut, {Op(OpIAdd, ut, {handle, m.ConstU(kind * 0x9E3779B9u)}), m.ConstU(0x85EBCA6Bu)}); // (PoolPlacesOf)
        const u32 first = Op(OpShiftRightLogical, ut, {h, m.ConstU(18)});
        const u32 second = Op(OpShiftRightLogical, ut, {Op(OpIMul, ut, {Op(OpBitwiseXor, ut, {h, Op(OpShiftRightLogical, ut, {h, m.ConstU(15)})}), m.ConstU(0xC2B2AE35u)}), m.ConstU(18)});
        u32 slot = m.ConstU(kPoolMissing);
        for (const u32 place : {second, first}) {
            const u32 at = Op(OpShiftLeftLogical, ut, {place, m.ConstU(1)}), key = word(at), w = word(Op(OpIAdd, ut, {at, m.ConstU(1)}));
            const u32 is = Op(OpLogicalAnd, bt, {Op(OpIEqual, bt, {key, handle}), Op(OpIEqual, bt, {Op(OpShiftRightLogical, ut, {w, m.ConstU(16)}), m.ConstU(ir::PoolWord(kind, 0) >> 16)})});
            slot = Op(OpSelect, ut, {is, Op(OpBitwiseAnd, ut, {w, m.ConstU(0xFFFF)}), slot});
        }
        const u32 result = array_tmp_, there = m.Id(), not_there = m.Id(), missing = m.Id(), merge = m.Id(), merge2 = m.Id();
        m.Put(b, OpStore, {result, Op(OpCompositeConstruct, v4f, {none, none, none, none})});
        const u32 can = Op(OpULessThan, bt, {slot, m.ConstU(ir::kPoolSlots)});
        m.Put(b, OpSelectionMerge, {merge, 0});
        m.Put(b, OpBranchConditional, {can, there, not_there});
        m.Put(b, OpLabel, {there});
        pool_slot_ = slot;
        m.Put(b, OpStore, {result, Texture(in, t)});
        pool_slot_ = 0;
        m.Put(b, OpBranch, {merge});
        m.Put(b, OpLabel, {not_there});
        const u32 unknown = Op(OpIEqual, bt, {slot, m.ConstU(kPoolMissing)});
        m.Put(b, OpSelectionMerge, {merge2, 0});
        m.Put(b, OpBranchConditional, {unknown, missing, merge2});
        m.Put(b, OpLabel, {missing});
        const u32 at = Op(OpIAdd, ut, {m.ConstU(kind * ir::kPoolMisses), Op(OpShiftRightLogical, ut, {h, m.ConstU(26)})});
        m.Put(b, OpStore, {Op(OpAccessChain, m.Ptr(ScStorageBuffer, ut), {pool_misses_, m.ConstU(0), at}), handle});
        m.Put(b, OpBranch, {merge2});
        m.Put(b, OpLabel, {merge2});
        m.Put(b, OpBranch, {merge});
        m.Put(b, OpLabel, {merge});
        array_grads_.clear();
        return Op(OpLoad, v4f, {result});
    }
    static constexpr u32 kPoolMissing = 0x10000;
    u32 pool_table_ = 0, pool_misses_ = 0, pool_slot_ = 0; // the last: while one of the pool is read, its number
    u32 NotUniform(u32 id) { if (pool_slot_) m_.Put(m_.decorations, OpDecorate, {id, DecNonUniform}); return id; }
    u32 array_tmp_ = 0;
    std::vector<u32> array_grads_; // while sampling one of an array: the gradients, in the order of TexInfo::grad_arg
    u32 Texture(const ir::Inst& in, const ir::TexInfo& t) {
        Module& m = m_;
        if (const auto c = iface_.texture_compare.find(t.handle); t.shadow && c != iface_.texture_compare.end()) { // read plainly, compared here
            ir::TexInfo plain = t;
            plain.shadow = false;
            plain.gather_comp = 0;
            const u32 texel = Texture(in, plain), ft = m.F32(), v4f = m.Vec(ft, 4), one = m.ConstF(1.0f), zero = m.ConstF(0.0f);
            const u32 ref = val_.at(in.args[t.dref_arg]);
            u32 out[4] = {zero, zero, zero, zero};
            for (u32 k = 0; k < (t.kind == ir::TexKind::Gather ? 4u : 1u); ++k) {
                const u32 v = Op(OpCompositeExtract, ft, {texel, k});
                static constexpr u32 kOps[8] = {0, OpFOrdLessThan, OpFOrdEqual, OpFOrdLessThanEqual, OpFOrdGreaterThan, OpFOrdNotEqual, OpFOrdGreaterThanEqual, 0};
                out[k] = c->second == 0 ? zero : c->second == 7 ? one : c->second > 7 ? v : Op(OpSelect, ft, {Op(kOps[c->second], m.Bool(), {ref, v}), one, zero});
            }
            return Op(OpCompositeConstruct, v4f, {out[0], out[1], out[2], out[3]});
        }
        if (t.image >= 0) return RecordSize(t, val_.at(in.args[t.lod_arg]));
        if (iface_.texture_absent.count(t.handle)) { // nothing the program can read is bound there
            const u32 none = m.ConstF(0.0f);
            return Op(OpCompositeConstruct, m.Vec(m.F32(), 4), {none, none, none, none});
        }
        const auto [var, img_t, si_t, comp_t, integer] = tex_var_.at(t.handle);
        const u32 ft = m.F32(), it = m.I32(), v4f = m.Vec(ft, 4);
        // an integer image's texels: read as a vector of its component type, kept as bits
        auto texels = [&](u32 op, const std::vector<u32>& args) {
            if (!integer) return OpV(op, v4f, args);
            return Op(OpBitcast, v4f, {OpV(op, m.Vec(comp_t, 4), args)});
        };
        auto A = [&](int k) { return val_.at(in.args[k]); };
        auto G = [&](u32 k) { return array_grads_.empty() ? A(t.grad_arg + static_cast<int>(k)) : array_grads_[k]; };
        if (!si_t) return BufferFetch(t, in, var, img_t, comp_t, integer);
        const u32 si = NotUniform(Op(OpLoad, si_t, {t.pool() ? NotUniform(Op(OpAccessChain, m.Ptr(ScUniformConstant, si_t), {var, NotUniform(Op(OpCopyObject, m.U32(), {pool_slot_}))})) : var}));
        const u32 nc = ir::TexCoords(t.dim);
        const bool frag = stage_ == SpirvStage::Fragment;
        if (t.kind == ir::TexKind::QuerySize) {
            const u32 img = NotUniform(Op(OpImage, img_t, {si}));
            const u32 n = (t.dim == ir::TexDim::Cube ? 2 : nc) + (t.array ? 1 : 0);
            const u32 size = t.ms ? Op(OpImageQuerySize, m.Vec(it, n), {img}) : Op(OpImageQuerySizeLod, n == 1 ? it : m.Vec(it, n), {img, Op(OpBitcast, it, {A(t.lod_arg)})});
            const u32 levels = t.ms ? m.Const(it, 1) : Op(OpImageQueryLevels, it, {img});
            u32 c[4];
            for (u32 k = 0; k < 3; ++k) c[k] = k < n ? (n == 1 ? size : Op(OpCompositeExtract, it, {size, k})) : m.Const(it, 0);
            c[3] = levels;
            for (u32& x : c) x = Op(OpBitcast, ft, {x});
            return Op(OpCompositeConstruct, v4f, {c[0], c[1], c[2], c[3]});
        }
        // texel offsets: signed fields of the packed register (4 bits; 8 for gather), either known
        // at translation (ConstOffset) or, for gathers, a register (Offset)
        const u32 bits = t.kind == ir::TexKind::Gather ? 8 : 4;
        auto const_offset = [&]() -> u32 {
            std::vector<u32> c;
            for (u32 k = 0; k < nc; ++k) c.push_back(m.Const(it, static_cast<u32>(static_cast<i32>(t.offset_value << (32 - bits * (k + 1))) >> (32 - bits))));
            if (c.size() == 1) return c[0];
            const u32 type = m.Vec(it, nc), id = m.Id(); // (the type first: it may add to the globals)
            std::vector<u32>& g = m.globals;
            g.push_back((static_cast<u32>(c.size()) + 3) << 16 | OpConstantComposite);
            g.push_back(type);
            g.push_back(id);
            g.insert(g.end(), c.begin(), c.end());
            return id;
        };
        auto offset_vec = [&]() -> u32 {
            std::vector<u32> c;
            for (u32 k = 0; k < nc; ++k) {
                const u32 up = Op(OpShiftLeftLogical, m.U32(), {A(t.offset_arg), m.ConstU(32 - bits * (k + 1))});
                c.push_back(Op(OpShiftRightArithmetic, it, {Op(OpBitcast, it, {up}), m.ConstU(32 - bits)}));
            }
            return Vector(it, c);
        };
        auto offset_operand = [&](u32& mask, std::vector<u32>& ops) {
            if (t.offset_const) { mask |= ImgConstOffset; ops.push_back(const_offset()); }
            else if (t.offset_arg >= 0) { caps_.insert(CapImageGatherExtended); mask |= ImgOffset; ops.push_back(offset_vec()); }
        };
        if (t.kind == ir::TexKind::Fetch) {
            std::vector<u32> c;
            for (u32 k = 0; k < nc; ++k) c.push_back(Op(OpBitcast, it, {A(static_cast<int>(k))}));
            if (t.array_arg >= 0) c.push_back(Op(OpBitcast, it, {A(t.array_arg)}));
            const u32 img = NotUniform(Op(OpImage, img_t, {si}));
            const u32 lod = t.lod_arg >= 0 ? Op(OpBitcast, it, {A(t.lod_arg)}) : m.Const(it, 0);
            if (t.offset_arg >= 0) { // a register offset: added to the coordinates (Vulkan has no Offset on fetches)
                for (u32 k = 0; k < nc; ++k) {
                    const u32 up = Op(OpShiftLeftLogical, m.U32(), {A(t.offset_arg), m.ConstU(32 - bits * (k + 1))});
                    c[k] = Op(OpIAdd, it, {c[k], Op(OpShiftRightArithmetic, it, {Op(OpBitcast, it, {up}), m.ConstU(32 - bits)})});
                }
            }
            u32 mask = t.ms ? u32{ImgSample} : u32{ImgLod}; // (the image operands follow in the order of their bits)
            std::vector<u32> ops{t.ms ? Op(OpBitcast, it, {A(t.ms_arg)}) : lod};
            if (t.offset_const && t.ms) { // the offset's bit is below Sample's: added to the coordinates instead
                for (u32 k = 0; k < nc; ++k)
                    c[k] = Op(OpIAdd, it, {c[k], m.Const(it, static_cast<u32>(static_cast<i32>(t.offset_value << (32 - bits * (k + 1))) >> (32 - bits)))});
            } else if (t.offset_const) offset_operand(mask, ops);
            std::vector<u32> args{img, Vector(it, c), mask};
            args.insert(args.end(), ops.begin(), ops.end());
            return texels(OpImageFetch, args);
        }
        std::vector<u32> c;
        for (u32 k = 0; k < nc; ++k) c.push_back(A(static_cast<int>(k)));
        const auto size_at = [&](u32 level) { // the image's size in texels at a level (an int), a float for each coordinate
            caps_.insert(CapImageQuery);
            const u32 n = (t.dim == ir::TexDim::Cube ? 2 : nc) + (t.array ? 1 : 0);
            const u32 size = Op(OpImageQuerySizeLod, n == 1 ? it : m.Vec(it, n), {NotUniform(Op(OpImage, img_t, {si})), level});
            std::vector<u32> o;
            for (u32 k = 0; k < nc; ++k) o.push_back(Op(OpConvertSToF, ft, {n == 1 ? size : Op(OpCompositeExtract, it, {size, k})}));
            return o;
        };
        std::vector<u32> rect; // coordinates in texels: divided by these
        if (iface_.texture_rect.count(t.handle) && t.dim != ir::TexDim::Cube) {
            rect = size_at(m.Const(it, 0));
            for (u32 k = 0; k < nc; ++k) c[k] = Op(OpFDiv, ft, {c[k], rect[k]});
        }
        if (t.offset_arg >= 0 && t.kind == ir::TexKind::Sample && t.dim != ir::TexDim::Cube) {
            // A register offset of a sample, which Vulkan has not: added in texels of the level that is read. (Between
            // two levels, the texels of the nearer one.)
            u32 level = m.Const(it, 0);
            const bool explicit_level = t.lod == ir::TexLod::Explicit || (t.lod == ir::TexLod::Bias && !frag);
            u32 lod = 0;
            if (explicit_level) lod = A(t.lod_arg);
            else if (t.lod == ir::TexLod::Grad) { // log2 of the longer gradient, in texels of level 0
                const std::vector<u32> full = size_at(m.Const(it, 0));
                u32 square[2] = {};
                for (int way = 0; way < 2; ++way)
                    for (u32 k = 0; k < nc; ++k) {
                        const u32 g = G(2 * k + static_cast<u32>(way)), d = rect.empty() ? Op(OpFMul, ft, {g, full[k]}) : g, sq = Op(OpFMul, ft, {d, d});
                        square[way] = square[way] ? Op(OpFAdd, ft, {square[way], sq}) : sq;
                    }
                lod = Op(OpFMul, ft, {Ext(GlslLog2, ft, {Ext(GlslNMax, ft, {Ext(GlslNMax, ft, {square[0], square[1]}), m.ConstF(1.0f)})}), m.ConstF(0.5f)});
            }
            else if (frag && t.lod != ir::TexLod::Zero && t.lod != ir::TexLod::Grad) {
                lod = Op(OpCompositeExtract, ft, {OpV(OpImageQueryLod, m.Vec(ft, 2), {si, Vector(ft, c)}), 0});
                if (t.lod == ir::TexLod::Bias) lod = Op(OpFAdd, ft, {lod, A(t.lod_arg)});
            }
            if (lod) {
                const u32 last = Op(OpConvertSToF, ft, {Op(OpISub, it, {Op(OpImageQueryLevels, it, {NotUniform(Op(OpImage, img_t, {si}))}), m.Const(it, 1)})});
                level = Op(OpConvertFToS, it, {Ext(GlslNMin, ft, {Ext(GlslNMax, ft, {Op(OpFAdd, ft, {lod, m.ConstF(0.5f)}), m.ConstF(0.0f)}), last})});
            }
            const std::vector<u32> size = size_at(level);
            const u32 off = offset_vec();
            for (u32 k = 0; k < nc; ++k) {
                const u32 o = Op(OpConvertSToF, ft, {nc == 1 ? off : Op(OpCompositeExtract, it, {off, k})});
                c[k] = Op(OpFAdd, ft, {c[k], Op(OpFDiv, ft, {o, size[k]})});
            }
        }
        if (t.kind == ir::TexKind::Gather && iface_.gather_nudge && t.dim == ir::TexDim::D2) {
            const std::vector<u32> size = size_at(m.Const(it, 0));
            for (u32 k = 0; k < 2; ++k) c[k] = Op(OpFAdd, ft, {c[k], Op(OpFDiv, ft, {m.ConstF(0x1p-9f), size[k]})});
        }
        if (t.kind == ir::TexKind::QueryLod) {
            const u32 q = OpV(OpImageQueryLod, m.Vec(ft, 2), {si, Vector(ft, c)});
            return Op(OpCompositeConstruct, v4f, {Op(OpCompositeExtract, ft, {q, 0}), Op(OpCompositeExtract, ft, {q, 1}), m.ConstF(0.0f), m.ConstF(0.0f)});
        }
        if (t.array_arg >= 0) c.push_back(Op(OpConvertUToF, ft, {A(t.array_arg)}));
        const u32 coord = Vector(ft, c);
        if (t.kind == ir::TexKind::Gather) {
            std::vector<u32> args{si, coord, t.shadow ? A(t.dref_arg) : m.ConstU(t.gather_comp)};
            u32 mask = 0;
            std::vector<u32> ops;
            offset_operand(mask, ops);
            if (mask) { args.push_back(mask); args.insert(args.end(), ops.begin(), ops.end()); }
            return t.shadow ? OpV(OpImageDrefGather, v4f, args) : texels(OpImageGather, args);
        }
        // sampling: implicit level (and bias) only in pixel shaders; elsewhere level 0 (plus the bias)
        std::vector<u32> args{si, coord};
        if (t.shadow) args.push_back(A(t.dref_arg));
        bool implicit = false;
        u32 mask = 0;
        std::vector<u32> ops;
        switch (t.lod) {
        case ir::TexLod::Implicit: if (frag) implicit = true; else { mask |= ImgLod; ops.push_back(m.ConstF(0.0f)); } break;
        case ir::TexLod::Zero: mask |= ImgLod; ops.push_back(m.ConstF(0.0f)); break;
        case ir::TexLod::Bias: // outside pixel shaders the implicit level is 0, so the level is the bias itself
            if (frag) { implicit = true; mask |= ImgBias; } else mask |= ImgLod;
            ops.push_back(A(t.lod_arg));
            break;
        case ir::TexLod::Explicit: mask |= ImgLod; ops.push_back(A(t.lod_arg)); break;
        case ir::TexLod::Grad: {
            std::vector<u32> dx, dy;
            for (u32 k = 0; k < nc; ++k) { dx.push_back(G(2 * k)); dy.push_back(G(2 * k + 1)); }
            for (u32 k = 0; k < rect.size(); ++k) { dx[k] = Op(OpFDiv, ft, {dx[k], rect[k]}); dy[k] = Op(OpFDiv, ft, {dy[k], rect[k]}); }
            mask |= ImgGrad; ops.push_back(Vector(ft, dx)); ops.push_back(Vector(ft, dy));
            break;
        }
        }
        if (t.offset_const) offset_operand(mask, ops); // (register offsets are in the coordinates)
        if (mask) { args.push_back(mask); args.insert(args.end(), ops.begin(), ops.end()); }
        if (t.shadow) {
            const u32 d = OpV(implicit ? OpImageSampleDrefImplicitLod : OpImageSampleDrefExplicitLod, ft, args);
            return Op(OpCompositeConstruct, v4f, {d, m.ConstF(0.0f), m.ConstF(0.0f), m.ConstF(0.0f)});
        }
        return texels(implicit ? OpImageSampleImplicitLod : OpImageSampleExplicitLod, args);
    }

    // ---- storage images: their records ------------------------------------------------------------
    void DeclareImages() {
        if (p_.uses_global) window_of_ = GroupGlobalAccesses(p_, 8, &untraced_, &hints_);
        if (!iface_.direct_images || stage_ == SpirvStage::TestCompute || std::all_of(hints_.begin(), hints_.end(), [](const auto& b) { return b.first == ~0u; })) hints_.clear();
        if (p_.images.empty() && hints_.empty()) return;
        Module& m = m_;
        const u32 arr = m.Array(m.Vec(m.U32(), 4), static_cast<u32>(p_.images.size()) * ir::kImageWords / 4 + static_cast<u32>(hints_.size()) * kHintWords / 4), st = m.Struct({arr}, 0x3000);
        m.Put(m.decorations, OpDecorate, {arr, DecArrayStride, 16});
        m.Put(m.decorations, OpDecorate, {st, DecBlock});
        m.Put(m.decorations, OpMemberDecorate, {st, 0, DecOffset, 0});
        image_var_ = m.Id();
        m.Put(m.decorations, OpDecorate, {image_var_, DecDescriptorSet, 0});
        m.Put(m.decorations, OpDecorate, {image_var_, DecBinding, stage_ == SpirvStage::TestCompute ? 65u : iface_.image_binding});
        m.Put(m.globals, OpVariable, {m.Ptr(ScUniform, st), image_var_, ScUniform});
    }
    u32 ImageWord(u32 use, u32 word) {
        Module& m = m_;
        return Op(OpLoad, m.U32(), {Op(OpAccessChain, m.Ptr(ScUniform, m.U32()), {image_var_, m.ConstU(0), m.ConstU(use * 4 + word / 4), m.ConstU(word % 4)})});
    }
    // The size of an image the program does not sample, from its record (gpu/vk/images.h).
    u32 RecordSize(const ir::TexInfo& t, u32 lod) {
        Module& m = m_;
        const u32 ut = m.U32(), ft = m.F32(), use = static_cast<u32>(t.image);
        auto level = [&](u32 v) {
            const u32 s = Op(OpSelect, ut, {Op(OpULessThan, m.Bool(), {lod, m.ConstU(32)}), lod, m.ConstU(31)});
            const u32 x = Op(OpShiftRightLogical, ut, {v, s});
            return Op(OpSelect, ut, {Op(OpIEqual, m.Bool(), {x, m.ConstU(0)}), m.ConstU(1), x});
        };
        // the height and depth are 0 where the image has none; bit 31 of the depth: slices, halved at each level
        auto none = [&](u32 v, u32 x) { return Op(OpSelect, ut, {Op(OpIEqual, m.Bool(), {v, m.ConstU(0)}), m.ConstU(0), x}); };
        const u32 w = ImageWord(use, ir::ImgQueryWidth), h = ImageWord(use, ir::ImgQueryHeight), d = ImageWord(use, ir::ImgQueryDepth);
        const u32 count = Op(OpBitwiseAnd, ut, {d, m.ConstU(0x7FFFFFFFu)});
        const u32 slices = Op(OpINotEqual, m.Bool(), {count, d});
        const u32 depth = Op(OpSelect, ut, {slices, level(count), count});
        u32 c[4] = {level(w), none(h, level(h)), depth, ImageWord(use, ir::ImgQueryLevels)};
        for (u32& x : c) x = Op(OpBitcast, ft, {x});
        return Op(OpCompositeConstruct, m.Vec(ft, 4), {c[0], c[1], c[2], c[3]});
    }

    // ---- global memory ---------------------------------------------------------------------------
    // A storage buffer at the global table binding, { uvec4 unused; u64 e[]; }: a page table (gpu/vk/global_pages.h).
    // e[0] is the scratch area's device address, e[1 + (address >> 24)] says where in e[] the 4096 pages of those 16 MiB
    // are, and each of them is the device's address of 4 KiB, or the scratch area's for a page that is not there. An access
    // is two reads and no branch: a search with a loop, copied by the driver into every access, made its compiler
    // work for seconds on programs that follow pointers.
    void DeclareGlobal() {
        Module& m = m_;
        const u32 u64t = m.U64(), arr = m.RuntimeArray(u64t), st = m.Struct({m.Vec(m.U32(), 4), arr}, 0x2000);
        m.Put(m.decorations, OpDecorate, {arr, DecArrayStride, 8});
        m.Put(m.decorations, OpDecorate, {st, DecBlock});
        m.Put(m.decorations, OpMemberDecorate, {st, 0, DecOffset, 0});
        m.Put(m.decorations, OpMemberDecorate, {st, 1, DecOffset, 16});
        m.Put(m.decorations, OpMemberDecorate, {st, 0, DecNonWritable});
        m.Put(m.decorations, OpMemberDecorate, {st, 1, DecNonWritable});
        global_table_ = m.Id();
        m.Put(m.decorations, OpDecorate, {global_table_, DecDescriptorSet, 0});
        m.Put(m.decorations, OpDecorate, {global_table_, DecBinding, stage_ == SpirvStage::TestCompute ? 64u : iface_.global_table_binding});
        m.Put(m.globals, OpVariable, {m.Ptr(ScStorageBuffer, st), global_table_, ScStorageBuffer});
    }
    u32 TableWord(u32 index) { return Op(OpLoad, m_.U64(), {Op(OpAccessChain, m_.Ptr(ScStorageBuffer, m_.U64()), {global_table_, m_.ConstU(1), index})}); }
    // The device's address of the page that a guest address is in (two words of it).
    u32 PageOf(u32 lo, u32 hi) {
        Module& m = m_;
        const u32 ut = m.U32();
        const u32 part = Op(OpBitwiseOr, ut, {Op(OpShiftLeftLogical, ut, {hi, m.ConstU(8)}), Op(OpShiftRightLogical, ut, {lo, m.ConstU(24)})});
        const u32 top = Op(OpSelect, ut, {Op(OpULessThan, m.Bool(), {hi, m.ConstU(kPageParts >> 8)}), part, m.ConstU(kPageParts)});
        const u32 pages = Op(OpUConvert, ut, {TableWord(Op(OpIAdd, ut, {top, m.ConstU(1)}))});
        return TableWord(Op(OpIAdd, ut, {pages, Op(OpBitwiseAnd, ut, {Op(OpShiftRightLogical, ut, {lo, m.ConstU(12)}), m.ConstU(kPagesInPart - 1)})}));
    }
    // A pointer to the device's word of a guest address; with `miss`, also whether the address is nowhere (it is the scratch
    // area then). Where the program's buffers are is told with the draw (hints_), and a pointer into one of them needs no table.
    u32 GlobalPointer(u32 access, u32 lo, u32 hi, u32* miss = nullptr) {
        Module& m = m_;
        std::vector<u32>& b = m.body;
        const u32 u64t = m.U64(), ut = m.U32(), bt = m.Bool(), p32 = m.Ptr(ScPhysicalStorageBuffer, ut);
        const auto wide = [&] { return Op(OpBitwiseAnd, u64t, {Op(OpBitwiseOr, u64t, {Op(OpUConvert, u64t, {lo}), Op(OpShiftLeftLogical, u64t, {Op(OpUConvert, u64t, {hi}), m.ConstU(32)})}), Const64(~u64{3})}); };
        if (iface_.direct_images && p_.insts[access].aux) { // (an image that is not there has no texels: nothing gets here)
            if (miss) *miss = m.ConstB(false);
            return Op(OpConvertUToPtr, p32, {wide()});
        }
        const auto word = [&](u32 page) { return Op(OpIAdd, u64t, {page, Op(OpUConvert, u64t, {Op(OpBitwiseAnd, ut, {lo, m.ConstU(0xFFC)})})}); };
        // the words of one instruction are in one page (the hardware wants them aligned): one look for all of them
        const ir::Inst& in = p_.insts[access];
        u32 base = in.args[0], off = 0;
        if (const ir::Inst& sum = p_.insts[base]; sum.op == ir::Opcode::IAdd && p_.insts[sum.args[1]].op == ir::Opcode::Imm && p_.insts[sum.args[1]].imm < 16) { off = p_.insts[sum.args[1]].imm; base = sum.args[0]; }
        const auto looked = [&](auto&& look) {
            const bool same = last_page_.page && !in.guarded && last_page_.base == base && last_page_.at == in.guest_offset && !(in.op == ir::Opcode::GlobalLoad && in.imm);
            if (!same) last_page_ = {look(), base, in.guest_offset};
            if (in.guarded) { const u32 page = last_page_.page; last_page_ = {}; return page; }
            return last_page_.page;
        };
        const u32 nowhere = TableWord(m.ConstU(0));
        const auto note = [&](u32 none) { // the address is left behind (gpu/vk/global_memory.h), once, at the end of the program
            if (missed_) m.Put(b, OpStore, {missed_, Op(OpSelect, u64t, {none, wide(), Op(OpLoad, u64t, {missed_})})});
        };
        const bool told = stage_ != SpirvStage::Fragment || untraced_.count(access); // (pixel programs that store are drawn more slowly)
        const u32 w = window_of_.at(access);
        if (w >= hints_.size() || hints_[w].first == ~0u) {
            bool first = false;
            const u32 page = looked([&] { first = true; return PageOf(lo, hi); });
            const u32 none = Op(OpIEqual, bt, {page, nowhere});
            if (first && told) note(none);
            if (miss) *miss = none;
            return Op(OpConvertUToPtr, p32, {word(page)});
        }
        const Window& at = windows_.at(w);
        const u32 a = wide(), d = Op(OpISub, u64t, {a, at.base});
        const u32 inside = Op(OpULessThan, bt, {d, at.size}), from = Op(OpIAdd, u64t, {at.host, d});
        const u32 before = m.Id(), other = m.Id(), ready = m.Id();
        m.Put(b, OpBranch, {before});
        m.Put(b, OpLabel, {before});
        m.Put(b, OpSelectionMerge, {ready, 0});
        m.Put(b, OpBranchConditional, {inside, ready, other});
        m.Put(b, OpLabel, {other});
        const u32 page = PageOf(lo, hi), none = Op(OpIEqual, bt, {page, nowhere}), there = word(page);
        if (told) note(none);
        m.Put(b, OpBranch, {ready});
        m.Put(b, OpLabel, {ready});
        const u32 host = m.Id();
        m.Put(b, OpPhi, {u64t, host, from, before, there, other});
        if (miss) {
            *miss = m.Id();
            m.Put(b, OpPhi, {bt, *miss, m.ConstB(false), before, none, other});
        }
        return Op(OpConvertUToPtr, p32, {host});
    }
    // What the program could not reach, for the next time.
    void LeaveMissed() {
        if (!missed_) return;
        Module& m = m_;
        std::vector<u32>& b = m.body;
        const u32 u64t = m.U64(), ut = m.U32(), p32 = m.Ptr(ScPhysicalStorageBuffer, ut), some = m.Id(), end = m.Id();
        const u32 a = Op(OpLoad, u64t, {missed_});
        const u32 any = Op(OpINotEqual, m.Bool(), {a, Const64(0)});
        m.Put(b, OpSelectionMerge, {end, 0});
        m.Put(b, OpBranchConditional, {any, some, end});
        m.Put(b, OpLabel, {some});
        const u32 slot = Op(OpBitwiseAnd, u64t, {Op(OpShiftRightLogical, u64t, {a, m.ConstU(25)}), Const64(kMisses - 1)});
        const u32 to = Op(OpIAdd, u64t, {Op(OpIAdd, u64t, {TableWord(m.ConstU(0)), Const64(kMissesAt)}), Op(OpShiftLeftLogical, u64t, {slot, m.ConstU(3)})});
        m.Put(b, OpStore, {Op(OpConvertUToPtr, p32, {to}), Op(OpUConvert, ut, {a}), MemAligned, 4});
        m.Put(b, OpStore, {Op(OpConvertUToPtr, p32, {Op(OpIAdd, u64t, {to, Const64(4)})}), Op(OpUConvert, ut, {Op(OpShiftRightLogical, u64t, {a, m.ConstU(32)})}), MemAligned, 4});
        m.Put(b, OpBranch, {end});
        m.Put(b, OpLabel, {end});
    }
    u32 Const64(u64 v) { // 64-bit constant (two literal words)
        Module& m = m_;
        auto it = const64_.find(v);
        if (it != const64_.end()) return it->second;
        const u32 id = m.Id();
        m.Put(m.globals, OpConstant, {m.U64(), id, static_cast<u32>(v), static_cast<u32>(v >> 32)});
        const64_[v] = id;
        return id;
    }

    // ---- 64-bit values in pairs of 32-bit words ----
    u32 Double(u32 lo, u32 hi) {
        uses_wide_ = true;
        return Op(OpBitcast, m_.F64(), {Op(OpCompositeConstruct, m_.Vec(m_.U32(), 2), {lo, hi})});
    }
    u32 ConstD(double v) {
        const u64 bits = std::bit_cast<u64>(v);
        auto it = constd_.find(bits);
        if (it != constd_.end()) return it->second;
        const u32 id = m_.Id();
        m_.Put(m_.globals, OpConstant, {m_.F64(), id, static_cast<u32>(bits), static_cast<u32>(bits >> 32)});
        return constd_[bits] = id;
    }
    template <typename Args>
    u32 Wide(const ir::Inst& in, const Args& A) {
        using namespace ir;
        Module& m = m_;
        uses_wide_ = true;
        const u32 dt = m.F64(), ft = m.F32(), ut = m.U32(), bt = m.Bool(), v2 = m.Vec(ut, 2);
        const auto d = [&](u32 k) { return Double(A(2 * k), A(2 * k + 1)); };
        const auto whole = [&](u32 type) { return Op(OpBitcast, type, {Op(OpCompositeConstruct, v2, {A(0), A(1)})}); };
        const auto word = [&](u32 x) { return Op(OpCompositeExtract, ut, {Op(OpBitcast, v2, {x}), in.aux}); };
        const auto floats = [&](u32 op, u32 x) { return Op(OpBitcast, ut, {Op(op, ft, {x})}); };
        // to an integer, towards zero: what is out of range is replaced before the conversion, which is undefined there
        const auto integer = [&](u32 op, u32 type, double low, double limit, u32 most) {
            const u32 x = Exact(Ext(GlslTrunc, dt, {d(0)})), high = Op(OpFOrdGreaterThanEqual, bt, {x, ConstD(limit)});
            const u32 bad = Op(OpLogicalOr, bt, {high, Op(OpIsNan, bt, {x})});
            const u32 in_range = Exact(Ext(GlslNMax, dt, {Op(OpSelect, dt, {bad, ConstD(0), x}), ConstD(low)}));
            return Op(OpSelect, type, {high, most, Op(op, type, {in_range})});
        };
        switch (static_cast<WideOp>(in.imm)) {
        case W_FAdd: return word(Exact(Op(OpFAdd, dt, {d(0), d(1)})));
        case W_FMul: return word(Exact(Op(OpFMul, dt, {d(0), d(1)})));
        case W_FFma: return word(Exact(Ext(GlslFma, dt, {d(0), d(1), d(2)})));
        case W_FMin: return word(Exact(Ext(GlslNMin, dt, {d(0), d(1)})));
        case W_FMax: return word(Exact(Ext(GlslNMax, dt, {d(0), d(1)})));
        case W_FRound0: return word(Exact(Ext(GlslRoundEven, dt, {d(0)})));
        case W_FRound1: return word(Exact(Ext(GlslFloor, dt, {d(0)})));
        case W_FRound2: return word(Exact(Ext(GlslCeil, dt, {d(0)})));
        case W_FRound3: return word(Exact(Ext(GlslTrunc, dt, {d(0)})));
        case W_F32ToF64: return word(Op(OpFConvert, dt, {Op(OpBitcast, ft, {A(0)})}));
        case W_S32ToF64: return word(Op(OpConvertSToF, dt, {Op(OpBitcast, m.I32(), {A(0)})}));
        case W_U32ToF64: return word(Op(OpConvertUToF, dt, {A(0)}));
        case W_S64ToF64: return word(Op(OpConvertSToF, dt, {whole(m.I64())}));
        case W_U64ToF64: return word(Op(OpConvertUToF, dt, {whole(m.U64())}));
        case W_F64ToF32: return floats(OpFConvert, d(0));
        case W_S64ToF32: return floats(OpConvertSToF, whole(m.I64()));
        case W_U64ToF32: return floats(OpConvertUToF, whole(m.U64()));
        case W_F64ToS32: return Op(OpBitcast, ut, {integer(OpConvertFToS, m.I32(), -2147483648.0, 2147483648.0, Op(OpBitcast, m.I32(), {m.ConstU(0x7FFFFFFF)}))});
        case W_F64ToU32: return integer(OpConvertFToU, ut, 0.0, 4294967296.0, m.ConstU(~0u));
        case W_F64ToS64: return word(integer(OpConvertFToS, m.I64(), -0x1p63, 0x1p63, Op(OpBitcast, m.I64(), {Const64(~u64{0} >> 1)})));
        case W_F64ToU64: return word(integer(OpConvertFToU, m.U64(), 0.0, 0x1p64, Const64(~u64{0})));
        }
        return m.ConstU(0);
    }

    u32 Special(u32 sr) {
        Module& m = m_;
        const u32 ut = m.U32();
        if (sr == 0x12) return m.ConstU(std::bit_cast<u32>(iface_.y_negate ? -1.0f : 1.0f));
        if (sr == ir::kSpecialSampleId) return Op(OpBitcast, ut, {Op(OpLoad, m.I32(), {sample_id_})});
        if (sr == ir::kSpecialCoverageMask) return Op(OpBitcast, ut, {Op(OpCompositeExtract, m.I32(), {Op(OpLoad, m.Array(m.I32(), 1), {coverage_in_}), 0})});
        if (sr == 0x13) return Op(OpSelect, ut, {Op(OpLoad, m.Bool(), {helper_}), m.ConstU(~0u), m.ConstU(0)});
        if (sr == 0x00 || (sr >= 0x38 && sr <= 0x3C)) { // the lane; the lanes equal to, below, up to, above, from this one
            const u32 lane = Lane();
            if (sr == 0) return lane;
            const u32 eq = Op(OpShiftLeftLogical, ut, {m.ConstU(1), lane}), lt = Op(OpISub, ut, {eq, m.ConstU(1)});
            if (sr == 0x38) return eq;
            if (sr == 0x39) return lt;
            if (sr == 0x3A) return Op(OpBitwiseOr, ut, {eq, lt});
            return Op(OpNot, ut, {sr == 0x3B ? Op(OpBitwiseOr, ut, {eq, lt}) : lt});
        }
        if (sr == 0x11) return Op(OpBitcast, ut, {Op(OpLoad, m.I32(), {invocation_id_})});
        if (sr == 0x1D) { // invocation info: the primitive's (or patch's) vertices in bits 23:16
            if (stage_ == SpirvStage::Geometry) return m.ConstU(iface_.geometry_input_vertices << 16);
            return Op(OpShiftLeftLogical, ut, {Op(OpBitcast, ut, {Op(OpLoad, m.I32(), {patch_vertices_})}), m.ConstU(16)});
        }
        const bool tid = sr >= 0x21 && sr <= 0x23;
        u32& var = tid ? local_id_ : group_id_;
        const u32 vec = Op(OpLoad, m.Vec(ut, 3), {var});
        return Op(OpCompositeExtract, ut, {vec, sr - (tid ? 0x21u : 0x25u)});
    }
    u32 helper_ = 0, lane_id_ = 0, patch_vertices_ = 0;
    u32 Invocation() { // the thread's number in the device's subgroup
        if (!lane_id_) {
            caps_.insert(CapGroupNonUniform);
            if (stage_ == SpirvStage::Fragment) lane_id_ = Var(ScInput, m_.U32(), {{DecBuiltIn, BuiltInSubgroupLocalInvocationId}, {DecFlat}});
            else lane_id_ = Var(ScInput, m_.U32(), {{DecBuiltIn, BuiltInSubgroupLocalInvocationId}});
        }
        return Op(OpLoad, m_.U32(), {lane_id_});
    }
    u32 Lane() {
        if (MeshOrTask()) return Op(OpBitwiseAnd, m_.U32(), {Op(OpLoad, m_.U32(), {local_index_}), m_.ConstU(31)});
        const u32 id = Invocation(); return iface_.wide_lanes ? Op(OpBitwiseAnd, m_.U32(), {id, m_.ConstU(31)}) : id;
    } // in its guest warp
    u32 BallotOf(u32 predicate) { // the 32 bits of the thread's warp
        Module& m = m_;
        const u32 ut = m.U32();
        caps_.insert(CapGroupNonUniform);
        caps_.insert(CapGroupNonUniformBallot);
        const u32 all = OpV(OpGroupNonUniformBallot, m.Vec(ut, 4), {m.ConstU(ScopeSubgroup), predicate});
        return iface_.wide_lanes ? Op(OpVectorExtractDynamic, ut, {all, Op(OpShiftRightLogical, ut, {Invocation(), m.ConstU(5)})}) : Op(OpCompositeExtract, ut, {all, 0});
    }
    void DeclareSpecials() {
        Module& m = m_;
        for (u32 sr : p_.specials) {
            if (sr >= 0x21 && sr <= 0x23 && !local_id_) local_id_ = Var(ScInput, m.Vec(m.U32(), 3), {{DecBuiltIn, BuiltInLocalInvocationId}});
            if (sr == 0x1D && stage_ != SpirvStage::Geometry) patch_vertices_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInPatchVertices}});
            if (sr == 0x13) helper_ = Var(ScInput, m.Bool(), {{DecBuiltIn, BuiltInHelperInvocation}});
            if (sr == ir::kSpecialSampleId) {
                sample_id_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInSampleId}, {DecFlat}});
                caps_.insert(CapSampleRateShading);
            }
            if (sr == ir::kSpecialCoverageMask) coverage_in_ = Var(ScInput, m.Array(m.I32(), 1), {{DecBuiltIn, BuiltInSampleMask}, {DecFlat}});
            if (sr >= 0x25 && sr <= 0x27 && !group_id_) group_id_ = Var(ScInput, m.Vec(m.U32(), 3), {{DecBuiltIn, BuiltInWorkgroupId}});
        }
    }
    u32 CbufBinding(u32 i) const { return stage_ == SpirvStage::TestCompute ? 1 + i : iface_.cbuf_binding_base + i; }

    // ---- graphics interfaces -------------------------------------------------------------------
    u32 Var(u32 sc, u32 type, std::initializer_list<std::initializer_list<u32>> decos) {
        Module& m = m_;
        const u32 v = m.Id();
        m.Put(m.globals, OpVariable, {m.Ptr(sc, type), v, sc});
        for (auto d : decos) {
            std::vector<u32> w{v};
            w.insert(w.end(), d);
            m.decorations.push_back((static_cast<u32>(w.size()) + 1) << 16 | OpDecorate);
            m.decorations.insert(m.decorations.end(), w.begin(), w.end());
        }
        interface_.push_back(v);
        return v;
    }
    u32 ScalarOf(AttrType t) { return t == AttrType::Float ? m_.F32() : t == AttrType::Sint ? m_.I32() : m_.U32(); }
    bool DeclareVertex(std::string& error) {
        Module& m = m_;
        if (iface_.indirect) {
            caps_.insert(CapDrawParameters);
            base_vertex_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInBaseVertex}});
            base_instance_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInBaseInstance}});
        }
        for (auto [addr, mode] : p_.inputs) {
            if (addr >= 0x80 && addr < 0x280) {
                const u32 slot = (addr - 0x80) / 16;
                if (!vin_var_.count(slot)) vin_var_[slot] = Var(ScInput, m.Vec(ScalarOf(iface_.vertex_input[slot]), 4), {{DecLocation, slot}});
            } else if (addr == 0x2FC) {
                vertex_id_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInVertexIndex}});
                const u32 st = m.Struct({m.I32()}, 0x56494400);
                m.Put(m.decorations, OpDecorate, {st, DecBlock});
                m.Put(m.decorations, OpMemberDecorate, {st, 0, DecOffset, 0});
                vertex_id_offset_ = m.Id();
                m.Put(m.globals, OpVariable, {m.Ptr(ScPushConstant, st), vertex_id_offset_, ScPushConstant});
            } else if (addr == 0x2F8) {
                instance_id_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInInstanceIndex}});
            } else {
                error = "vertex input " + std::to_string(addr) + " has no Vulkan equivalent here";
                return false;
            }
        }
        return DeclareOutputs(error);
    }
    // Whether a program's generic attributes use the place that a fixed one gets.
    template <typename Set> static bool Taken(const Set& all, u32 fixed) {
        for (const auto& x : all) {
            u32 a;
            if constexpr (std::is_same_v<std::decay_t<decltype(x)>, u32>) a = x; else a = x.first;
            if (!(a & ir::kPatchKey) && GenericAttribute(a & 0xFFFF) && VaryingLocation(a & 0xFFFF) == VaryingLocation(fixed)) return true;
        }
        return false;
    }
    // A mesh program's outputs are arrays: the values of one vertex are put together in variables of the thread first (MeshMain).
    u32 OutVar(u32 type, std::initializer_list<std::initializer_list<u32>> decos) {
        if (stage_ != SpirvStage::Mesh) return Var(ScOutput, type, decos);
        const u32 v = m_.Id();
        m_.Put(m_.globals, OpVariable, {m_.Ptr(ScPrivate, type), v, ScPrivate});
        return v;
    }
    u32 OutClass() const { return stage_ == SpirvStage::Mesh ? u32{ScPrivate} : u32{ScOutput}; }
    bool DeclareOutputs(std::string& error) {
        Module& m = m_;
        const bool gs = stage_ == SpirvStage::Geometry;
        if (iface_.clip_z) { // one more clip distance, in a place the program's own do not use
            u32 used = 0, size = 1;
            for (u32 addr : p_.outputs) if (addr >= 0x2C0 && addr < 0x2E0 && iface_.clip_planes) { used |= iface_.clip_planes & 1u << (addr - 0x2C0) / 4; size = 8; }
            clip_z_index_ = static_cast<u32>(std::countr_one(used));
            if (clip_z_index_ > 7) { error = "eight clip distances and depth clamped at one plane only"; return false; }
            clip_var_ = OutVar(m.Array(m.F32(), size), {{DecBuiltIn, BuiltInClipDistance}});
        }
        for (u32 addr : p_.outputs) {
            if (addr >= 0x70 && addr < 0x80) { if (!position_) position_ = OutVar(m.Vec(m.F32(), 4), {{DecBuiltIn, BuiltInPosition}, {DecInvariant}}); } // (the same position in every program that computes it so: a depth pass, then the colours where the depth is equal)
            else if (addr == 0x6C) { if (!point_size_) point_size_ = OutVar(m.F32(), {{DecBuiltIn, BuiltInPointSize}}); }
            else if (addr >= 0x2C0 && addr < 0x2E0) { if (!clip_var_ && iface_.clip_planes) clip_var_ = OutVar(m.Array(m.F32(), 8), {{DecBuiltIn, BuiltInClipDistance}}); }
            else if (addr == 0x64 && iface_.ignore_layer) continue;
            else if (addr == 0x64 || addr == 0x68) {
                if (addr == 0x64) layer_ = OutVar(m.I32(), {{DecBuiltIn, BuiltInLayer}});
                else viewport_ = OutVar(m.I32(), {{DecBuiltIn, BuiltInViewportIndex}});
                if (stage_ == SpirvStage::Mesh) {}
                else if (!gs) viewport_index_layer_ = true;
                else if (addr == 0x68) caps_.insert(CapMultiViewport);
            }
            else if (Varying(addr)) {
                const u32 slot = VaryingLocation(addr), comp = (addr % 16) / 4;
                if (FixedAttribute(addr) && Taken(p_.outputs, addr)) { error = "OpenGL's fixed attributes beside generic ones in the same places"; return false; }
                out_var_[addr] = OutVar(m.F32(), {{DecLocation, slot}, {DecComponent, comp}});
            } else {
                error = "output " + std::to_string(addr) + " has no Vulkan equivalent here";
                return false;
            }
        }
        if (iface_.point_size > 0.0f && !(point_size_ && iface_.point_size_program)) {
            if (!point_size_) point_size_ = OutVar(m.F32(), {{DecBuiltIn, BuiltInPointSize}});
            register_point_size_ = true;
        }
        if (point_size_ && (gs || stage_ == SpirvStage::TessEval)) caps_.insert(gs ? CapGeometryPointSize : CapTessellationPointSize);
        return iface_.feedback.empty() || DeclareFeedback(error);
    }
    // Transform feedback: a generic output is captured where it is; anything else (the position, an output
    // captured twice, one the program does not write) through an output of its own at a free location.
    bool DeclareFeedback(std::string& error) {
        Module& m = m_;
        caps_.insert(CapTransformFeedback);
        std::set<u32> used, captured;
        for (auto [addr, v] : out_var_) used.insert(VaryingLocation(addr) * 4 + addr % 16 / 4);
        auto capture = [&](u32 var, u32 at) {
            m.Put(m.decorations, OpDecorate, {var, DecXfbBuffer, at >> 16});
            m.Put(m.decorations, OpDecorate, {var, DecXfbStride, iface_.feedback_stride[(at >> 16) & 3]});
            m.Put(m.decorations, OpDecorate, {var, DecOffset, at & 0xFFFF});
        };
        u32 free = 115; // (below what the position and clip distances leave of 128 components)
        for (auto [at, addr] : iface_.feedback) {
            if (auto it = out_var_.find(addr); it != out_var_.end() && captured.insert(addr).second) { capture(it->second, at); continue; }
            while (free && used.count(free)) --free;
            if (!free) { error = "transform feedback of more outputs than there are locations"; return false; }
            if (stage_ == SpirvStage::Geometry && !p_.outputs.count(addr)) { error = "transform feedback of an attribute the geometry program does not write"; return false; }
            used.insert(free);
            const u32 v = Var(ScOutput, m.F32(), {{DecLocation, free / 4}, {DecComponent, free % 4}});
            capture(v, at);
            mirror_.push_back({addr, v});
        }
        return true;
    }
    // SET_POINT_SIZE, over anything the program wrote: at the end, or before each vertex a geometry
    // program emits.
    void RegisterPointSize() {
        if (register_point_size_) m_.Put(m_.body, OpStore, {point_size_, m_.ConstF(iface_.point_size)});
    }
    bool DeclareGeometry(std::string& error) {
        Module& m = m_;
        const u32 nv = iface_.geometry_input_vertices;
        for (auto [addr, mode] : p_.inputs) {
            if (addr == 0x60) { primitive_id_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInPrimitiveId}}); continue; }
            if (addr >= 0x70 && addr < 0x80) { if (!gs_position_) gs_position_ = Var(ScInput, m.Array(m.Vec(m.F32(), 4), nv), {{DecBuiltIn, BuiltInPosition}}); continue; }
            if (!Varying(addr)) { error = "geometry input " + std::to_string(addr) + " has no Vulkan equivalent here"; return false; }
            const u32 slot = VaryingLocation(addr), comp = (addr % 16) / 4;
            in_var_[addr] = Var(ScInput, m.Array(m.F32(), nv), {{DecLocation, slot}, {DecComponent, comp}});
        }
        if (p_.specials.count(0x11)) invocation_id_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInInvocationId}});
        if (!DeclareOutputs(error)) return false;
        if (!PassesThrough()) return true;
        for (u32 a = 0x70; a < 0x80; a += 4) if (!p_.outputs.count(a)) passed_.push_back(a);
        if (!passed_.empty()) {
            if (!gs_position_) gs_position_ = Var(ScInput, m.Array(m.Vec(m.F32(), 4), nv), {{DecBuiltIn, BuiltInPosition}});
            if (!position_) position_ = Var(ScOutput, m.Vec(m.F32(), 4), {{DecBuiltIn, BuiltInPosition}, {DecInvariant}});
        }
        for (u32 k = 0; k < kVaryingSlots * 4; ++k) {
            const u32 a = 0x80 + 4 * k;
            if (!(iface_.passed[k / 32] >> (k % 32) & 1) || !Varying(a) || p_.outputs.count(a)) continue;
            const u32 slot = VaryingLocation(a), comp = a % 16 / 4;
            if (!in_var_.count(a)) in_var_[a] = Var(ScInput, m.Array(m.F32(), nv), {{DecLocation, slot}, {DecComponent, comp}});
            out_var_[a] = Var(ScOutput, m.F32(), {{DecLocation, slot}, {DecComponent, comp}});
            passed_.push_back(a);
        }
        for (const u32 a : p_.outputs) {
            const u32 v = kept_[a] = m.Id();
            m.Put(m.globals, OpVariable, {m.Ptr(ScPrivate, m.U32()), v, ScPrivate, m.ConstU(a % 16 == 12 && Varying(a) ? 0x3F800000u : 0u)});
        }
        return true;
    }
    // Tessellation (both stages). kPatchVertices: the input arrays' size (gl_MaxPatchVertices).
    static constexpr u32 kPatchVertices = 32;
    u32 PatchLocation(u32 addr) const { return 31 - (addr - 0x20) / 16; }
    bool DeclareTess(std::string& error) {
        Module& m = m_;
        const bool tcs = stage_ == SpirvStage::TessControl;
        const u32 nout = std::max<u32>(1, p_.header.threads_per_input_primitive);
        auto patch_var = [&](u32 addr, u32 sc) -> bool {
            if (addr < 0x10) { if (!tess_outer_[sc == ScOutput]) tess_outer_[sc == ScOutput] = Var(sc, m.Array(m.F32(), 4), {{DecBuiltIn, BuiltInTessLevelOuter}, {DecPatch}}); return true; }
            if (addr < 0x18) { if (!tess_inner_[sc == ScOutput]) tess_inner_[sc == ScOutput] = Var(sc, m.Array(m.F32(), 2), {{DecBuiltIn, BuiltInTessLevelInner}, {DecPatch}}); return true; }
            if (addr < 0x20) { error = "patch attribute " + std::to_string(addr); return false; }
            const u32 loc = PatchLocation(addr), comp = (addr % 16) / 4;
            if (!patch_var_.count(addr)) patch_var_[addr] = Var(sc, m.F32(), {{DecLocation, loc}, {DecComponent, comp}, {DecPatch}});
            return true;
        };
        for (auto [key, mode] : p_.inputs) {
            const u32 addr = key & 0xFFFF;
            if (addr == 0x60 && !(key & ir::kPatchKey)) { primitive_id_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInPrimitiveId}}); continue; }
            if (key & ir::kPatchKey) { if (tcs) continue; if (!patch_var(addr, ScInput)) return false; continue; }
            if (!tcs && (addr == 0x2F0 || addr == 0x2F4)) { if (!tess_coord_) tess_coord_ = Var(ScInput, m.Vec(m.F32(), 3), {{DecBuiltIn, BuiltInTessCoord}}); continue; }
            if (addr >= 0x70 && addr < 0x80) { if (!gs_position_) gs_position_ = Var(ScInput, m.Array(m.Vec(m.F32(), 4), kPatchVertices), {{DecBuiltIn, BuiltInPosition}}); continue; }
            if (!Varying(addr)) { error = "tessellation input " + std::to_string(addr) + " has no Vulkan equivalent here"; return false; }
            const u32 slot = VaryingLocation(addr), comp = (addr % 16) / 4;
            in_var_[addr] = Var(ScInput, m.Array(m.F32(), kPatchVertices), {{DecLocation, slot}, {DecComponent, comp}});
        }
        if (p_.specials.count(0x11)) invocation_id_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInInvocationId}});
        if (!tcs) return DeclareOutputs(error);
        std::set<u32> out_locations;
        for (u32 key : p_.outputs) {
            const u32 addr = key & 0xFFFF;
            if (key & ir::kPatchKey) {
                if (!patch_var(addr, ScOutput)) return false;
                if (addr >= 0x20 && !out_locations.insert(PatchLocation(addr) * 4 + (addr % 16) / 4).second) { error = "patch location collision"; return false; }
                continue;
            }
            if (addr >= 0x70 && addr < 0x80) { if (!position_) position_ = Var(ScOutput, m.Array(m.Vec(m.F32(), 4), nout), {{DecBuiltIn, BuiltInPosition}}); continue; }
            if (!Varying(addr)) { error = "control output " + std::to_string(addr) + " has no Vulkan equivalent here"; return false; }
            const u32 slot = VaryingLocation(addr), comp = (addr % 16) / 4;
            if (!out_locations.insert(slot * 4 + comp).second) { error = "location collision between a per-vertex and a patch output"; return false; }
            out_var_[addr] = Var(ScOutput, m.Array(m.F32(), nout), {{DecLocation, slot}, {DecComponent, comp}});
        }
        return true;
    }
    u32 Clamp(u32 v, u32 n) { Module& m = m_; return Op(OpSelect, m.U32(), {Op(OpULessThan, m.Bool(), {v, m.ConstU(n)}), v, m.ConstU(n - 1)}); }
    u32 PatchPtr(u32 addr, u32 sc) {
        Module& m = m_;
        const u32 fp = m.Ptr(sc, m.F32());
        const bool out = sc == ScOutput;
        if (addr < 0x10) return Op(OpAccessChain, fp, {tess_outer_[out], m.ConstU(addr / 4)});
        if (addr < 0x18) return Op(OpAccessChain, fp, {tess_inner_[out], m.ConstU((addr - 0x10) / 4)});
        return patch_var_.at(addr);
    }
    u32 TessInput(const ir::Inst& in) {
        Module& m = m_;
        const u32 addr = in.imm;
        const bool tcs = stage_ == SpirvStage::TessControl;
        if (in.aux & ir::InOutput) { // control: an output read back
            if (!in.nargs) return ToU32(Op(OpLoad, m.F32(), {PatchPtr(addr, ScOutput)}), m.F32());
            const u32 idx = Clamp(val_.at(in.args[0]), std::max<u32>(1, p_.header.threads_per_input_primitive));
            const u32 ptr = addr >= 0x70 && addr < 0x80 ? Op(OpAccessChain, m.Ptr(ScOutput, m.F32()), {position_, idx, m.ConstU((addr - 0x70) / 4)})
                                                        : Op(OpAccessChain, m.Ptr(ScOutput, m.F32()), {out_var_.at(addr), idx});
            return ToU32(Op(OpLoad, m.F32(), {ptr}), m.F32());
        }
        if (in.aux & ir::InPatch) return ToU32(Op(OpLoad, m.F32(), {PatchPtr(addr, ScInput)}), m.F32());
        if (addr == 0x60) return ToU32(Op(OpLoad, m.I32(), {primitive_id_}), m.I32());
        if (!tcs && (addr == 0x2F0 || addr == 0x2F4))
            return ToU32(Op(OpCompositeExtract, m.F32(), {Op(OpLoad, m.Vec(m.F32(), 3), {tess_coord_}), addr == 0x2F0 ? 0u : 1u}), m.F32());
        const u32 idx = Clamp(val_.at(in.args[0]), kPatchVertices);
        const u32 ptr = addr >= 0x70 && addr < 0x80 ? Op(OpAccessChain, m.Ptr(ScInput, m.F32()), {gs_position_, idx, m.ConstU((addr - 0x70) / 4)})
                                                    : Op(OpAccessChain, m.Ptr(ScInput, m.F32()), {in_var_.at(addr), idx});
        return ToU32(Op(OpLoad, m.F32(), {ptr}), m.F32());
    }
    void TessOutput(const ir::Inst& in) {
        Module& m = m_;
        const u32 addr = in.imm, f = Op(OpBitcast, m.F32(), {val_.at(in.args[0])});
        if (in.aux & ir::InPatch) { m.Put(m.body, OpStore, {PatchPtr(addr, ScOutput), f}); return; }
        const u32 idx = Clamp(val_.at(in.args[1]), std::max<u32>(1, p_.header.threads_per_input_primitive));
        const u32 ptr = addr >= 0x70 && addr < 0x80 ? Op(OpAccessChain, m.Ptr(ScOutput, m.F32()), {position_, idx, m.ConstU((addr - 0x70) / 4)})
                                                    : Op(OpAccessChain, m.Ptr(ScOutput, m.F32()), {out_var_.at(addr), idx});
        m.Put(m.body, OpStore, {ptr, f});
    }
    bool DeclareFragment(std::string& error) {
        Module& m = m_;
        for (auto [addr, mode] : p_.inputs) {
            if ((mode & 0xF) == ir::InFragCoord) {
                if (!frag_coord_) frag_coord_ = Var(ScInput, m.Vec(m.F32(), 4), {{DecBuiltIn, BuiltInFragCoord}});
                continue;
            }
            if (addr == 0x2E0 || addr == 0x2E4) { if (!point_coord_) point_coord_ = Var(ScInput, m.Vec(m.F32(), 2), {{DecBuiltIn, BuiltInPointCoord}}); continue; }
            if (addr == 0x60) { primitive_id_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInPrimitiveId}, {DecFlat}}); caps_.insert(CapGeometry); continue; }
            if (addr == 0x64 || addr == 0x68) {
                if (addr == 0x64) layer_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInLayer}, {DecFlat}});
                else viewport_ = Var(ScInput, m.I32(), {{DecBuiltIn, BuiltInViewportIndex}, {DecFlat}});
                caps_.insert(CapGeometry); // (either builtin may be read with the Geometry / MultiViewport capability)
                if (addr == 0x68) caps_.insert(CapMultiViewport);
                continue;
            }
            if (addr == 0x3FC) { front_facing_ = Var(ScInput, m.Bool(), {{DecBuiltIn, BuiltInFrontFacing}}); continue; }
            if (!Varying(addr)) { error = "pixel input " + std::to_string(addr) + " has no Vulkan equivalent here"; return false; }
            const u32 slot = VaryingLocation(addr), comp = (addr % 16) / 4;
            const u32 kind = mode & 0xF;
            std::vector<std::vector<u32>> d = {{DecLocation, slot}, {DecComponent, comp}};
            const bool whole = iface_.per_primitive[(addr - 0x80) / 128] >> ((addr - 0x80) / 4 % 32) & 1; // (one value for the primitive: no interpolation)
            if (whole) d.push_back({DecPerPrimitive});
            if (kind == ir::InRaw && !whole) d.push_back({DecFlat});
            if (kind == ir::InScreenLinear && !whole) d.push_back({DecNoPerspective});
            if ((mode & ir::InCentroid) && !whole) d.push_back({DecCentroid});
            const u32 v = m.Id();
            m.Put(m.globals, OpVariable, {m.Ptr(ScInput, m.F32()), v, ScInput});
            for (auto& x : d) {
                std::vector<u32> w{v};
                w.insert(w.end(), x.begin(), x.end());
                m.decorations.push_back((static_cast<u32>(w.size()) + 1) << 16 | OpDecorate);
                m.decorations.insert(m.decorations.end(), w.begin(), w.end());
            }
            interface_.push_back(v);
            in_var_[addr] = v;
        }
        // the interpolated perspective inputs also read FragCoord.w (the translator asks for it)
        for (u32 t = 0; t < 8; ++t)
            if (iface_.color_broadcast) {
                if (t < iface_.color_broadcast && WritesColor(0)) color_var_[t] = Var(ScOutput, m.Vec(ScalarOf(iface_.color_output[t]), 4), {{DecLocation, t}});
            } else if (WritesColor(t) || (iface_.constant_color && t < iface_.constant_targets && !iface_.dual_source)) {
                if (!iface_.dual_source) color_var_[t] = Var(ScOutput, m.Vec(ScalarOf(iface_.color_output[t]), 4), {{DecLocation, t}});
                else if (t < 2) color_var_[t] = Var(ScOutput, m.Vec(ScalarOf(iface_.color_output[0]), 4), {{DecLocation, 0}, {DecIndex, t}});
            } else if (t == 1 && iface_.dual_source && WritesColor(0)) // blending reads it: something known, as a component that is not written
                color_var_[t] = Var(ScOutput, m.Vec(ScalarOf(iface_.color_output[0]), 4), {{DecLocation, 0}, {DecIndex, t}});
        if (p_.sample_mask_reg >= 0) sample_mask_ = Var(ScOutput, m.Array(m.I32(), 1), {{DecBuiltIn, BuiltInSampleMask}});
        if (p_.depth_reg >= 0) frag_depth_ = Var(ScOutput, m.F32(), {{DecBuiltIn, BuiltInFragDepth}});
        return true;
    }
    bool WritesColor(u32 t) const { return std::any_of(p_.color_reg[t].begin(), p_.color_reg[t].end(), [](int r) { return r >= 0; }); }
    // The finished position (transform feedback has it as it was): the viewport's coordinate swizzle, window
    // coordinates where the viewport transform is off, and the clip distance of a depth plane.
    void FinishPosition() {
        if (!position_ || (iface_.position_swizzle == StageInterface::kPositionAsIs && !iface_.window_width && !iface_.clip_z)) return;
        Module& m = m_;
        const u32 v4 = m.Vec(m.F32(), 4), p = Op(OpLoad, v4, {position_});
        u32 c[4];
        for (u32 k = 0; k < 4; ++k) {
            const u32 s = iface_.position_swizzle >> (4 * k) & 7;
            c[k] = Op(OpCompositeExtract, m.F32(), {p, s >> 1});
            if (s & 1) c[k] = Op(OpFNegate, m.F32(), {c[k]});
        }
        if (iface_.window_width) // (the division by w is taken to happen as always: x / w is the pixel)
            for (u32 k = 0; k < 2; ++k)
                c[k] = Op(OpFSub, m.F32(), {Op(OpFMul, m.F32(), {c[k], m.ConstF(2.0f / static_cast<float>(std::max<u16>(k ? iface_.window_height : iface_.window_width, 1)))}), c[3]});
        const u32 z = iface_.position_swizzle & StageInterface::kHalveDepth ? Op(OpFMul, m.F32(), {Op(OpFAdd, m.F32(), {c[2], c[3]}), m.ConstF(0.5f)}) : c[2];
        m.Put(m.body, OpStore, {position_, Op(OpCompositeConstruct, v4, {c[0], c[1], z, c[3]})});
        if (iface_.clip_z) {
            const u32 at = Op(OpAccessChain, m.Ptr(OutClass(), m.F32()), {clip_var_, m.ConstU(clip_z_index_)});
            m.Put(m.body, OpStore, {at, iface_.clip_z == StageInterface::kClipNear ? c[2] : Op(iface_.clip_z == StageInterface::kClipFar ? OpFSub : OpFAdd, m.F32(), {c[3], c[2]})});
        }
    }
    // What a program does last, after either way of leaving it (pc_var_ tells which).
    void End() {
        LeaveMissed();
        if (stage_ == SpirvStage::TestCompute) StoreState();
        if (stage_ == SpirvStage::Fragment) FragmentEpilogue();
        if (stage_ == SpirvStage::Vertex || stage_ == SpirvStage::TessEval) { RegisterPointSize(); FinishPosition(); }
        if (PassesThrough()) PassThrough();
    }
    // A loop that never ends stops the graphics card, and with it every program on the computer. It happens when a program
    // reads what a program left out should have written. No program for this console takes this many turns.
    u32 TooManyTurns() {
        Module& m = m_;
        const u32 turns = Op(OpIAdd, m.U32(), {Op(OpLoad, m.U32(), {turns_}), m.ConstU(1)});
        m.Put(m.body, OpStore, {turns_, turns});
        return Op(OpUGreaterThanEqual, m.Bool(), {turns, m.ConstU(stage_ == SpirvStage::Compute || stage_ == SpirvStage::TestCompute ? kMostTurnsCompute : kMostTurns)});
    }
    // The program as loops and selections (structure.h).
    bool Shaped(const std::vector<ShapeEvent>& shape, std::string& error) {
        Module& m = m_;
        std::vector<u32>& b = m.body;
        struct Open { u32 merge = 0, cont = 0, other = 0, cases = 0; std::vector<u32> labels; };
        std::vector<Open> loops, selections;
        bool open = true; // whether the block being written has not ended yet
        auto label = [&](u32 id) { m.Put(b, OpLabel, {id}); open = true; };
        auto go = [&](u32 to) { if (open) m.Put(b, OpBranch, {to}); open = false; };
        auto leave = [&](u32 pc) {
            m.Put(b, OpStore, {pc_var_, m.ConstU(pc)});
            End();
            m.Put(b, OpReturn, {});
            open = false;
        };
        auto after = [&](u32 id, bool reached) {
            label(id);
            if (!reached) { m.Put(b, OpUnreachable, {}); open = false; }
        };
        for (size_t e = 0; e < shape.size(); ++e) {
            const ShapeEvent& ev = shape[e];
            switch (ev.kind) {
            case ShapeEvent::Code:
                if (!Block(p_.blocks[ev.at], error)) return false;
                break;
            case ShapeEvent::If: {
                Open s;
                const u32 then = m.Id();
                s.merge = m.Id();
                s.other = m.Id();
                m.Put(b, OpSelectionMerge, {s.merge, 0});
                m.Put(b, OpBranchConditional, {val_.at(p_.blocks[ev.at].cond), then, s.other});
                selections.push_back(s);
                label(then);
                break;
            }
            case ShapeEvent::Else: go(selections.back().merge); label(selections.back().other); break;
            case ShapeEvent::EndIf: case ShapeEvent::EndSwitch: {
                const u32 merge = selections.back().merge;
                go(merge);
                selections.pop_back();
                after(merge, ev.at != 0);
                break;
            }
            case ShapeEvent::Switch: {
                Open s;
                s.merge = m.Id();
                std::vector<u32> table;
                u32 other = s.merge; // (one of the cases always has the other values)
                u32 depth = 0;
                for (size_t k = e + 1;; ++k) { // the cases of this switch
                    if (shape[k].kind == ShapeEvent::Switch) ++depth;
                    if (shape[k].kind == ShapeEvent::EndSwitch && depth-- == 0) break;
                    if (shape[k].kind != ShapeEvent::Case || depth) continue;
                    s.labels.push_back(m.Id());
                    if (shape[k].other) other = s.labels.back();
                    for (u32 v : shape[k].values) { table.push_back(v); table.push_back(s.labels.back()); }
                }
                m.Put(b, OpSelectionMerge, {s.merge, 0});
                b.push_back((3 + static_cast<u32>(table.size())) << 16 | OpSwitch);
                b.push_back(val_.at(p_.blocks[ev.at].cond));
                b.push_back(other);
                b.insert(b.end(), table.begin(), table.end());
                selections.push_back(s);
                open = false;
                break;
            }
            case ShapeEvent::Case: go(selections.back().merge); label(selections.back().labels[selections.back().cases++]); break;
            case ShapeEvent::Loop: {
                Open l;
                const u32 header = m.Id(), body = m.Id();
                l.merge = m.Id();
                l.cont = m.Id();
                l.other = header;
                go(header);
                label(header);
                m.Put(b, OpLoopMerge, {l.merge, l.cont, 0});
                go(body);
                label(body);
                loops.push_back(l);
                break;
            }
            case ShapeEvent::EndLoop: {
                const Open l = loops.back();
                loops.pop_back();
                go(l.cont);
                label(l.cont);
                m.Put(b, OpBranchConditional, {TooManyTurns(), l.merge, l.other});
                label(l.merge);
                if (!ev.at) leave(kExitPc); // (only after too many turns)
                break;
            }
            case ShapeEvent::Break: go(loops.back().merge); break;
            case ShapeEvent::Continue: go(loops.back().cont); break;
            case ShapeEvent::Exit: leave(kExitPc); break;
            case ShapeEvent::Kill: leave(kKillPc); break;
            }
        }
        return true;
    }
    void FragmentEpilogue() {
        Module& m = m_;
        std::vector<u32>& b = m.body;
        const u32 u32t = m.U32(), boolt = m.Bool();
        const u32 pc3 = m.Id(), killed = m.Id(), kill_label = m.Id(), out_label = m.Id(), end = m.Id();
        m.Put(b, OpLoad, {u32t, pc3, pc_var_});
        m.Put(b, OpIEqual, {boolt, killed, pc3, m.ConstU(kKillPc)});
        m.Put(b, OpSelectionMerge, {end, 0});
        m.Put(b, OpBranchConditional, {killed, kill_label, out_label});
        m.Put(b, OpLabel, {kill_label});
        m.Put(b, OpKill, {});
        m.Put(b, OpLabel, {out_label});
        if (iface_.alpha_func != 7) { // the alpha test: colour output 0's alpha against the reference
            const u32 pass_label = m.Id(), fail_label = m.Id();
            u32 pass = 0;
            if (iface_.alpha_func == 0 || p_.color_reg[0][3] < 0) {
                pass = m.ConstB(false); // never passes (also when no alpha is written: taken as failing)
            } else {
                const u32 bits = m.Id();
                m.Put(b, OpLoad, {u32t, bits, reg_var_.at(p_.color_reg[0][3])});
                const u32 a = Op(OpBitcast, m.F32(), {bits}), ref = m.ConstF(iface_.alpha_ref);
                static const u32 kOp[7] = {0, OpFOrdLessThan, OpFOrdEqual, OpFOrdLessThanEqual, OpFOrdGreaterThan, OpFUnordNotEqual, OpFOrdGreaterThanEqual};
                pass = Op(kOp[iface_.alpha_func], boolt, {a, ref});
            }
            m.Put(b, OpSelectionMerge, {pass_label, 0});
            m.Put(b, OpBranchConditional, {pass, pass_label, fail_label});
            m.Put(b, OpLabel, {fail_label});
            m.Put(b, OpKill, {});
            m.Put(b, OpLabel, {pass_label});
        }
        for (auto [t, var] : color_var_) {
            const u32 scalar = ScalarOf(iface_.color_output[iface_.dual_source ? 0 : t]);
            const u32 vec = m.Vec(scalar, 4);
            u32 c[4];
            for (u32 k = 0; k < 4; ++k) {
                if (iface_.constant_color) { c[k] = scalar == u32t ? m.ConstU(iface_.constant_rgba[k]) : Op(OpBitcast, scalar, {m.ConstU(iface_.constant_rgba[k])}); continue; }
                const int reg = p_.color_reg[iface_.color_broadcast ? 0 : t][k];
                if (reg < 0) { c[k] = scalar == m.F32() ? m.ConstF(k == 3 ? 1.0f : 0.0f) : scalar == u32t ? m.ConstU(k == 3) : Op(OpBitcast, scalar, {m.ConstU(k == 3)}); continue; } // (a component the program does not write: undefined)
                const u32 v = m.Id();
                m.Put(b, OpLoad, {u32t, v, reg_var_.at(reg)});
                c[k] = scalar == u32t ? v : Op(OpBitcast, scalar, {v});
                if (const u32 sat = iface_.color_saturate >> (4 * t); scalar == m.F32() && (sat & 1)) // (a NaN becomes the lower bound)
                    c[k] = Ext(GlslNMin, scalar, {Ext(GlslNMax, scalar, {c[k], m.ConstF(sat & 2 ? -1.0f : 0.0f)}), m.ConstF(1.0f)});
            }
            if (iface_.alpha_to_red >> t & 1) c[0] = c[3];
            const u32 comp = m.Id();
            m.Put(b, OpCompositeConstruct, {vec, comp, c[0], c[1], c[2], c[3]});
            m.Put(b, OpStore, {var, comp});
        }
        if (sample_mask_) {
            const u32 v = m.Id(), ptr = m.Id();
            m.Put(b, OpLoad, {u32t, v, reg_var_.at(p_.sample_mask_reg)});
            m.Put(b, OpAccessChain, {m.Ptr(ScOutput, m.I32()), ptr, sample_mask_, m.ConstU(0)});
            m.Put(b, OpStore, {ptr, Op(OpBitcast, m.I32(), {v})});
        }
        if (frag_depth_) {
            const u32 v = m.Id();
            m.Put(b, OpLoad, {u32t, v, reg_var_.at(p_.depth_reg)});
            m.Put(b, OpStore, {frag_depth_, Op(OpBitcast, m.F32(), {v})});
        }
        m.Put(b, OpBranch, {end});
        m.Put(b, OpLabel, {end});
    }
    // ---- task and mesh programs ------------------------------------------------------------------
    bool MeshOrTask() const { return stage_ == SpirvStage::Task || stage_ == SpirvStage::Mesh; }
    // Lines of 32 words: a vertex's (or primitive's) component k is in line k of its group of 32.
    static u32 Lines(u32 count, size_t components) { return (count + 31) / 32 * static_cast<u32>(components); }
    bool DeclareMesh(std::string& error) {
        Module& m = m_;
        const u32 ut = m.U32();
        const StageInterface::Mesh& s = iface_.mesh;
        const auto global = [&](u32 sc, u32 type) { const u32 v = m.Id(); m.Put(m.globals, OpVariable, {m.Ptr(sc, type), v, sc}); return v; };
        if (!s.threads || s.threads > 128) { error = "a task or mesh program of " + std::to_string(s.threads) + " threads"; return false; }
        local_index_ = Var(ScInput, ut, {{DecBuiltIn, BuiltInLocalInvocationIndex}});
        if (!group_id_) group_id_ = Var(ScInput, m.Vec(ut, 3), {{DecBuiltIn, BuiltInWorkgroupId}});
        if (s.payload_words) payload_ = global(ScTaskPayload, m.Array(ut, s.payload_words));
        if (stage_ == SpirvStage::Task) {
            if (!s.payload_words) { error = "a task program that hands nothing on"; return false; }
            stage_out_ = payload_;
            stage_out_words_ = s.payload_words;
            return true;
        }
        if (!s.vertices || !s.primitives || s.vertices > 256 || s.primitives > 512 || !s.corners || s.corners > 3) { error = "a mesh program of " + std::to_string(s.vertices) + " vertices and " + std::to_string(s.primitives) + " primitives"; return false; }
        of_vertex_ = OutputMap(p_.header);
        for (u32 a : of_vertex_) if (a != 0x64 && a != 0x68 && a != 0x60 && !const_cast<std::set<u32>&>(p_.outputs).count(a)) { error = "a mesh program's outputs are not told"; return false; }
        stage_out_words_ = 32 * (Lines(s.vertices, of_vertex_.size()) + Lines(s.primitives, s.of_primitive.size()));
        if (!stage_out_words_) { error = "a mesh program without outputs (" + std::to_string(s.vertices) + " vertices, " + std::to_string(s.primitives) + " primitives, " + std::to_string(s.corners) + " corners, " + std::to_string(s.threads) +
                    " threads, " + std::to_string(s.payload_words) + " words of payload; a header of type " + std::to_string(static_cast<u32>(p_.header.shader_type)) + ")"; return false; }
        stage_out_ = global(ScWorkgroup, m.Array(ut, stage_out_words_));
        map_words_ = s.primitives * s.corners;
        map_ = global(ScWorkgroup, m.Array(ut, map_words_)); // (a word for each corner: threads write bytes side by side)
        primitive_count_ = global(ScWorkgroup, ut);
        return DeclareOutputs(error);
    }
    u32 StageWord(u32 what, u32 at) {
        Module& m = m_;
        const u32 ut = m.U32(), bt = m.Bool(), space = what & 3, w = Op(OpShiftRightLogical, ut, {at, m.ConstU(2)});
        const auto part = [&](u32 v) { return what & ir::StageBytes ? Op(OpBitwiseAnd, ut, {Op(OpShiftRightLogical, ut, {v, Op(OpShiftLeftLogical, ut, {Op(OpBitwiseAnd, ut, {at, m.ConstU(3)}), m.ConstU(3)})}), m.ConstU(0xFF)}) : v; };
        const auto word = [&](u32 var, u32 sc, u32 words) { // (out of it: 0)
            const u32 in_range = Op(OpULessThan, bt, {w, m.ConstU(words)});
            return Op(OpSelect, ut, {in_range, Op(OpLoad, ut, {Op(OpAccessChain, m.Ptr(sc, ut), {var, Op(OpSelect, ut, {in_range, w, m.ConstU(0)})})}), m.ConstU(0)});
        };
        if (space == ir::StageIn) {
            const u32 number = Op(OpCompositeExtract, ut, {Op(OpLoad, m.Vec(ut, 3), {group_id_}), 0});
            const u32 given = stage_ == SpirvStage::Mesh && payload_ ? word(payload_, ScTaskPayload, iface_.mesh.payload_words) : m.ConstU(0);
            return part(Op(OpSelect, ut, {Op(OpIEqual, bt, {w, m.ConstU(0)}), number, given}));
        }
        if (space == ir::StageOut) return part(word(stage_out_, stage_ == SpirvStage::Task ? u32{ScTaskPayload} : u32{ScWorkgroup}, stage_out_words_));
        return m.ConstU(0); // (nobody was seen to read the map back)
    }
    void StageStoreWord(u32 what, u32 at, u32 value) {
        Module& m = m_;
        const u32 ut = m.U32(), bt = m.Bool();
        const auto when = [&](u32 cond, const auto& f) {
            const u32 then = m.Id(), merge = m.Id();
            m.Put(m.body, OpSelectionMerge, {merge, 0});
            m.Put(m.body, OpBranchConditional, {cond, then, merge});
            m.Put(m.body, OpLabel, {then});
            f();
            m.Put(m.body, OpBranch, {merge});
            m.Put(m.body, OpLabel, {merge});
        };
        if ((what & 3) == ir::StageOut) {
            const u32 w = Op(OpShiftRightLogical, ut, {at, m.ConstU(2)});
            when(Op(OpULessThan, bt, {w, m.ConstU(stage_out_words_)}),
                 [&] { m.Put(m.body, OpStore, {Op(OpAccessChain, m.Ptr(stage_ == SpirvStage::Task ? u32{ScTaskPayload} : u32{ScWorkgroup}, ut), {stage_out_, w}), value}); });
            return;
        }
        const u32 at_count = Op(OpULessThan, bt, {at, m.ConstU(4)}), k = Op(OpISub, ut, {at, m.ConstU(4)});
        when(at_count, [&] { m.Put(m.body, OpStore, {primitive_count_, what & ir::StageBytes ? Op(OpBitwiseAnd, ut, {value, m.ConstU(0xFF)}) : value}); });
        for (u32 b = 0; b < (what & ir::StageBytes ? 1u : 4u); ++b) {
            const u32 n = Op(OpIAdd, ut, {k, m.ConstU(b)});
            when(Op(OpLogicalAnd, bt, {Op(OpLogicalNot, bt, {at_count}), Op(OpULessThan, bt, {n, m.ConstU(map_words_)})}), [&] {
                m.Put(m.body, OpStore, {Op(OpAccessChain, m.Ptr(ScWorkgroup, ut), {map_, n}), Op(OpBitwiseAnd, ut, {Op(OpShiftRightLogical, ut, {value, m.ConstU(8 * b)}), m.ConstU(0xFF)})});
            });
        }
    }
    void MeshMain(u32 program) {
        Module& m = m_;
        std::vector<u32>& b = m.body;
        const u32 ut = m.U32(), bt = m.Bool(), ft = m.F32(), it = m.I32();
        const StageInterface::Mesh& s = iface_.mesh;
        const auto barrier = [&] { m.Put(b, OpControlBarrier, {m.ConstU(ScopeWorkgroup), m.ConstU(ScopeWorkgroup), m.ConstU(0x108)}); }; // AcquireRelease, WorkgroupMemory
        m.Put(b, OpFunction, {m.Void(), main_, 0, m.Fn(m.Void())});
        m.Put(b, OpLabel, {m.Id()});
        const u32 turn = m.Id();
        m.Put(b, OpVariable, {m.Ptr(ScFunction, ut), turn, ScFunction});
        const u32 count = stage_ == SpirvStage::Task ? Op(OpAccessChain, m.Ptr(ScTaskPayload, ut), {payload_, m.ConstU(1)}) : primitive_count_;
        // (a program whose threads all end early writes no number: none)
        const u32 first = Op(OpIEqual, bt, {Op(OpLoad, ut, {local_index_}), m.ConstU(0)}), then = m.Id(), merge = m.Id();
        m.Put(b, OpSelectionMerge, {merge, 0});
        m.Put(b, OpBranchConditional, {first, then, merge});
        m.Put(b, OpLabel, {then});
        m.Put(b, OpStore, {count, m.ConstU(0)});
        m.Put(b, OpBranch, {merge});
        m.Put(b, OpLabel, {merge});
        barrier();
        Op(OpFunctionCall, m.Void(), {program});
        barrier();
        if (stage_ == SpirvStage::Task) {
            const u32 n = Ext(GlslUMinimum, ut, {Op(OpLoad, ut, {count}), m.ConstU(65535)});
            m.Put(b, OpEmitMeshTasks, {n, m.ConstU(1), m.ConstU(1), payload_});
            m.Put(b, OpFunctionEnd, {});
            return;
        }
        // what the stage hands on: built-ins in a block for the vertices and one for the primitives, the others by themselves
        const u32 f4 = m.Vec(ft, 4);
        u32 clips = 0;
        for (u32 a : p_.outputs) if (a >= 0x2C0 && a < 0x2E0 && iface_.clip_planes) clips = 8;
        if (iface_.clip_z && !clips) clips = 1;
        std::vector<u32> members{f4, ft};
        if (clip_var_) members.push_back(m.Array(ft, clips));
        const u32 vblock = clip_var_ ? m.Struct({members[0], members[1], members[2]}, 0x4D530001) : m.Struct({members[0], members[1]}, 0x4D530001);
        m.Put(m.decorations, OpDecorate, {vblock, DecBlock});
        m.Put(m.decorations, OpMemberDecorate, {vblock, 0, DecBuiltIn, BuiltInPosition});
        m.Put(m.decorations, OpMemberDecorate, {vblock, 1, DecBuiltIn, BuiltInPointSize});
        if (clip_var_) m.Put(m.decorations, OpMemberDecorate, {vblock, 2, DecBuiltIn, BuiltInClipDistance});
        const u32 vout = Var(ScOutput, m.Array(vblock, s.vertices), {});
        std::map<u32, u32> generic, whole;
        for (const auto& [addr, var] : out_var_) generic[addr] = Var(ScOutput, m.Array(ft, s.vertices), {{DecLocation, VaryingLocation(addr)}, {DecComponent, addr % 16 / 4}});
        for (u32 addr : s.of_primitive) if (Varying(addr)) whole[addr] = Var(ScOutput, m.Array(ft, s.primitives), {{DecLocation, VaryingLocation(addr)}, {DecComponent, addr % 16 / 4}, {DecPerPrimitive}});
        const auto has = [&](u32 addr) { return std::find(s.of_primitive.begin(), s.of_primitive.end(), addr) != s.of_primitive.end() && !(addr == 0x64 && iface_.ignore_layer); };
        std::vector<std::pair<u32, u32>> fixed; // attribute, built-in
        for (const auto& [addr, what] : {std::pair<u32, u32>{0x60, BuiltInPrimitiveId}, {0x64, BuiltInLayer}, {0x68, BuiltInViewportIndex}}) if (has(addr)) fixed.push_back({addr, what});
        u32 pout = 0;
        if (!fixed.empty()) {
            const u32 pblock = fixed.size() == 1 ? m.Struct({it}, 0x4D530002) : fixed.size() == 2 ? m.Struct({it, it}, 0x4D530002) : m.Struct({it, it, it}, 0x4D530002);
            m.Put(m.decorations, OpDecorate, {pblock, DecBlock});
            for (u32 k = 0; k < fixed.size(); ++k) { m.Put(m.decorations, OpMemberDecorate, {pblock, k, DecBuiltIn, fixed[k].second}); m.Put(m.decorations, OpMemberDecorate, {pblock, k, DecPerPrimitive}); }
            pout = Var(ScOutput, m.Array(pblock, s.primitives), {});
        }
        const u32 corners = s.corners == 1 ? ut : m.Vec(ut, s.corners);
        const u32 iout = Var(ScOutput, m.Array(corners, s.primitives), {{DecBuiltIn, s.corners == 1 ? BuiltInPointIndices : s.corners == 2 ? BuiltInLineIndices : BuiltInTriangleIndices}});

        const u32 all = Ext(GlslUMinimum, ut, {Op(OpLoad, ut, {count}), m.ConstU(s.primitives)});
        m.Put(b, OpSetMeshOutputs, {Op(OpSelect, ut, {Op(OpIEqual, bt, {all, m.ConstU(0)}), m.ConstU(0), m.ConstU(s.vertices)}), all});
        // each thread its share
        const auto each = [&](u32 end, const auto& f) {
            const u32 head = m.Id(), body = m.Id(), cont = m.Id(), done = m.Id();
            m.Put(b, OpStore, {turn, Op(OpLoad, ut, {local_index_})});
            m.Put(b, OpBranch, {head});
            m.Put(b, OpLabel, {head});
            const u32 n = Op(OpLoad, ut, {turn});
            const u32 more = Op(OpULessThan, bt, {n, end});
            m.Put(b, OpLoopMerge, {done, cont, 0});
            m.Put(b, OpBranchConditional, {more, body, done});
            m.Put(b, OpLabel, {body});
            f(n);
            m.Put(b, OpBranch, {cont});
            m.Put(b, OpLabel, {cont});
            m.Put(b, OpStore, {turn, Op(OpIAdd, ut, {n, m.ConstU(s.threads)})});
            m.Put(b, OpBranch, {head});
            m.Put(b, OpLabel, {done});
        };
        const auto word = [&](u32 base, u32 n, u32 components, u32 k) { // component k of number n
            const u32 line = Op(OpIAdd, ut, {Op(OpIMul, ut, {Op(OpShiftRightLogical, ut, {n, m.ConstU(5)}), m.ConstU(components)}), m.ConstU(base + k)});
            const u32 at = Op(OpBitwiseOr, ut, {Op(OpShiftLeftLogical, ut, {line, m.ConstU(5)}), Op(OpBitwiseAnd, ut, {n, m.ConstU(31)})});
            return Op(OpLoad, ut, {Op(OpAccessChain, m.Ptr(ScWorkgroup, ut), {stage_out_, at})});
        };
        each(Op(OpSelect, ut, {Op(OpIEqual, bt, {all, m.ConstU(0)}), m.ConstU(0), m.ConstU(s.vertices)}), [&](u32 v) {
            const u32 one = m.ConstF(1.0f), zero = m.ConstF(0.0f);
            if (position_) m.Put(b, OpStore, {position_, Op(OpCompositeConstruct, f4, {zero, zero, zero, one})});
            if (clip_var_) for (u32 k = 0; k < clips; ++k) m.Put(b, OpStore, {Op(OpAccessChain, m.Ptr(ScPrivate, ft), {clip_var_, m.ConstU(k)}), zero});
            if (point_size_) m.Put(b, OpStore, {point_size_, one});
            for (u32 k = 0; k < of_vertex_.size(); ++k) if (of_vertex_[k] != 0x60 && of_vertex_[k] != 0x64 && of_vertex_[k] != 0x68) OutputNow(of_vertex_[k], word(0, v, static_cast<u32>(of_vertex_.size()), k));
            RegisterPointSize();
            FinishPosition();
            const auto to = [&](u32 type, u32 member) { return Op(OpAccessChain, m.Ptr(ScOutput, type), {vout, v, m.ConstU(member)}); };
            m.Put(b, OpStore, {to(f4, 0), position_ ? Op(OpLoad, f4, {position_}) : Op(OpCompositeConstruct, f4, {zero, zero, zero, one})});
            m.Put(b, OpStore, {to(ft, 1), point_size_ ? Op(OpLoad, ft, {point_size_}) : one});
            if (clip_var_) m.Put(b, OpStore, {to(m.Array(ft, clips), 2), Op(OpLoad, m.Array(ft, clips), {clip_var_})});
            for (const auto& [addr, var] : generic) m.Put(b, OpStore, {Op(OpAccessChain, m.Ptr(ScOutput, ft), {var, v}), Op(OpLoad, ft, {out_var_.at(addr)})});
        });
        const u32 base = Lines(s.vertices, of_vertex_.size()), parts = static_cast<u32>(s.of_primitive.size());
        each(all, [&](u32 n) {
            for (u32 k = 0; k < parts; ++k) {
                const u32 addr = s.of_primitive[k];
                if (const auto w = whole.find(addr); w != whole.end()) m.Put(b, OpStore, {Op(OpAccessChain, m.Ptr(ScOutput, ft), {w->second, n}), Op(OpBitcast, ft, {word(base, n, parts, k)})});
                for (u32 f = 0; f < fixed.size(); ++f) if (fixed[f].first == addr) m.Put(b, OpStore, {Op(OpAccessChain, m.Ptr(ScOutput, it), {pout, n, m.ConstU(f)}), Op(OpBitcast, it, {word(base, n, parts, k)})});
            }
            std::vector<u32> c;
            for (u32 k = 0; k < s.corners; ++k) {
                const u32 at = Op(OpIAdd, ut, {Op(OpIMul, ut, {n, m.ConstU(s.corners)}), m.ConstU(k)});
                c.push_back(Ext(GlslUMinimum, ut, {Op(OpLoad, ut, {Op(OpAccessChain, m.Ptr(ScWorkgroup, ut), {map_, at})}), m.ConstU(s.vertices - 1)}));
            }
            m.Put(b, OpStore, {Op(OpAccessChain, m.Ptr(ScOutput, corners), {iout, n}), s.corners == 1 ? c[0] : s.corners == 2 ? Op(OpCompositeConstruct, corners, {c[0], c[1]}) : Op(OpCompositeConstruct, corners, {c[0], c[1], c[2]})});
        });
        m.Put(b, OpReturn, {});
        m.Put(b, OpFunctionEnd, {});
    }
    u32 local_index_ = 0, payload_ = 0, stage_out_ = 0, stage_out_words_ = 0, map_ = 0, map_words_ = 0, primitive_count_ = 0;
    std::vector<u32> of_vertex_;
    void AppendInterface(std::vector<u32>& h) {
        // OpEntryPoint is the last instruction in h: extend its word count and append the ids
        size_t k = 0, last = 0;
        while (k < h.size()) { last = k; k += h[k] >> 16; }
        h[last] += static_cast<u32>(interface_.size()) << 16;
        h.insert(h.end(), interface_.begin(), interface_.end());
    }

private:
    const ir::Program& p_;
    SpirvStage stage_;
    DenormMode denorm_;
    StageInterface iface_;
    Module m_;
    u32 main_ = 0;
    u32 clip_z_index_ = 0;
    std::vector<u32> interface_;
    std::map<u32, u32> vin_var_, out_var_, in_var_, color_var_;
    u32 base_vertex_ = 0, base_instance_ = 0; // of a draw whose counts only the card knows
    u32 vertex_id_offset_ = 0, vertex_id_ = 0, instance_id_ = 0, position_ = 0, point_size_ = 0, clip_var_ = 0, frag_coord_ = 0, sample_mask_ = 0, frag_depth_ = 0;
    u32 tess_outer_[2] = {}, tess_inner_[2] = {}, tess_coord_ = 0; // [0] input, [1] output
    std::map<u32, u32> patch_var_;
    u32 global_table_ = 0, missed_ = 0, image_var_ = 0;
    struct Window { u32 base = 0, size = 0, host = 0; }; // where one of the program's buffers is (hints_)
    struct Page { u32 page = 0, base = 0, at = 0; } last_page_; // what the last instruction looked up, in this block
    std::vector<Window> windows_;
    std::vector<std::pair<u32, u32>> hints_; // SpirvResult::global_hints
    std::map<u32, u32> window_of_;
    std::set<u32> untraced_; // accesses through pointers whose origin is not known
    std::vector<std::pair<u32, u32>> mirror_; // outputs written again for transform feedback: address, variable
    std::map<u64, u32> const64_, constd_;
    bool uses_wide_ = false;
    struct TexVar { u32 var, image_type, sampled_type, component_type; bool integer; }; // sampled_type 0: a texel buffer
    std::map<u32, TexVar> tex_var_;
    std::set<u32> caps_;
    u32 shared_var_ = 0, shared_words_ = 0, shared_tmp_ = 0;
    std::vector<u32> passed_; // PassThrough: the components that go on as they came
    std::map<u32, u32> kept_; // ... and the variables of what the program writes itself
    bool viewport_index_layer_ = false, register_point_size_ = false;
    u32 guard_tmp_ = 0, cas_tmp_ = 0;
    u32 local_var_ = 0, local_words_ = 0, local_id_ = 0, group_id_ = 0, front_facing_ = 0, primitive_id_ = 0, gs_position_ = 0, invocation_id_ = 0, layer_ = 0, viewport_ = 0, point_coord_ = 0, sample_id_ = 0, coverage_in_ = 0;
    u32 glsl_ = 0, state_var_ = 0, pc_var_ = 0, turns_ = 0;
    const bool structured_ = [] { const char* e = std::getenv("NEXUS_SHADER_TABLE"); return !(e && *e == '1'); }(); // (for comparisons: the table of blocks for every program)
    std::map<u32, u32> reg_var_, pred_var_, cbuf_var_;
    std::set<u32> decorated_;
    std::unordered_map<u32, u32> block_index_;
    std::unordered_map<u32, u32> val_; // IR value -> SPIR-V id

    u32 TypeOf(ir::Type t) {
        switch (t) {
        case ir::Type::U1: return m_.Bool();
        case ir::Type::U32: return m_.U32();
        case ir::Type::F32: return m_.F32();
        default: return m_.Void();
        }
    }
    u32 Op(u32 op, u32 type, std::initializer_list<u32> args) {
        const u32 id = m_.Id();
        std::vector<u32>& b = m_.body;
        b.push_back((static_cast<u32>(args.size()) + 3) << 16 | op);
        b.push_back(type);
        b.push_back(id);
        b.insert(b.end(), args);
        return id;
    }
    u32 Exact(u32 id) { m_.Put(m_.decorations, OpDecorate, {id, DecNoContraction}); return id; }
    u32 Ext(u32 fn, u32 type, std::initializer_list<u32> args) {
        const u32 id = m_.Id();
        std::vector<u32>& b = m_.body;
        b.push_back((static_cast<u32>(args.size()) + 5) << 16 | OpExtInst);
        b.push_back(type);
        b.push_back(id);
        b.push_back(glsl_);
        b.push_back(fn);
        b.insert(b.end(), args);
        return id;
    }
    u32 SignBit(u32 v, bool abs) { // exact negate / absolute value on the bit pattern
        const u32 u = Op(OpBitcast, m_.U32(), {v});
        const u32 w = abs ? Op(OpBitwiseAnd, m_.U32(), {u, m_.ConstU(0x7FFFFFFFu)}) : Op(OpBitwiseXor, m_.U32(), {u, m_.ConstU(0x80000000u)});
        return Op(OpBitcast, m_.F32(), {w});
    }
    u32 Fcmp(u32 cond, u32 a, u32 b) {
        const u32 bt = m_.Bool();
        static const u32 ordered[] = {0, OpFOrdLessThan, OpFOrdEqual, OpFOrdLessThanEqual, OpFOrdGreaterThan, OpFOrdNotEqual, OpFOrdGreaterThanEqual};
        static const u32 unordered[] = {0, OpFUnordLessThan, OpFUnordEqual, OpFUnordLessThanEqual, OpFUnordGreaterThan, OpFUnordNotEqual, OpFUnordGreaterThanEqual};
        if (cond == ir::F_False) return m_.ConstB(false);
        if (cond == ir::F_True) return m_.ConstB(true);
        if (cond == ir::F_Num || cond == ir::F_Nan) {
            const u32 nan = Op(OpLogicalOr, bt, {Op(OpIsNan, bt, {a}), Op(OpIsNan, bt, {b})});
            return cond == ir::F_Nan ? nan : Op(OpLogicalNot, bt, {nan});
        }
        return Op(cond & 8 ? unordered[cond & 7] : ordered[cond & 7], bt, {a, b});
    }
    u32 Icmp(u32 cond, u32 a, u32 b) {
        const bool s = cond & ir::kIcmpSigned;
        static const u32 un[] = {0, OpULessThan, OpIEqual, OpULessThanEqual, OpUGreaterThan, OpINotEqual, OpUGreaterThanEqual};
        static const u32 sg[] = {0, OpSLessThan, OpIEqual, OpSLessThanEqual, OpSGreaterThan, OpINotEqual, OpSGreaterThanEqual};
        const u32 rel = cond & 7;
        if (rel == 0) return m_.ConstB(false);
        if (rel == 7) return m_.ConstB(true);
        return Op(s ? sg[rel] : un[rel], m_.Bool(), {a, b});
    }
    u32 Shift(u32 op, u32 a, u32 n) { // counts of 32 or more: 0, or the sign for arithmetic shifts
        const u32 ut = m_.U32();
        const u32 big = Op(OpUGreaterThanEqual, m_.Bool(), {n, m_.ConstU(32)});
        if (op == OpShiftRightArithmetic) {
            const u32 c = Op(OpSelect, ut, {big, m_.ConstU(31), n});
            return Op(op, ut, {a, c});
        }
        const u32 safe = Op(OpSelect, ut, {big, m_.ConstU(0), n});
        return Op(OpSelect, ut, {big, m_.ConstU(0), Op(op, ut, {a, safe})});
    }

    u32 ToU32(u32 v, u32 from) { return from == m_.U32() ? v : Op(OpBitcast, m_.U32(), {v}); }
    u32 Input(const ir::Inst& in) {
        Module& m = m_;
        const u32 addr = in.imm, kind = in.aux & 0xF;
        if (stage_ == SpirvStage::Vertex) {
            if (addr == 0x2F8 && iface_.indirect) return ToU32(Op(OpISub, m.I32(), {Op(OpLoad, m.I32(), {instance_id_}), Op(OpLoad, m.I32(), {base_instance_})}), m.I32());
            if (addr == 0x2F8) return ToU32(Op(OpLoad, m.I32(), {instance_id_}), m.I32());
            if (addr == 0x2FC) {
                const u32 at = Op(OpLoad, m.I32(), {Op(OpAccessChain, m.Ptr(ScPushConstant, m.I32()), {vertex_id_offset_, m.ConstU(0)})});
                const u32 id = Op(OpIAdd, m.I32(), {Op(OpLoad, m.I32(), {vertex_id_}), at});
                return ToU32(iface_.indirect && !iface_.ids_keep_base ? Op(OpISub, m.I32(), {id, Op(OpLoad, m.I32(), {base_vertex_})}) : id, m.I32());
            }
            const u32 slot = (addr - 0x80) / 16, scalar = ScalarOf(iface_.vertex_input[slot]);
            const u32 vec = Op(OpLoad, m.Vec(scalar, 4), {vin_var_.at(slot)});
            return ToU32(Op(OpCompositeExtract, scalar, {vec, (addr % 16) / 4}), scalar);
        }
        if (stage_ == SpirvStage::TessControl || stage_ == SpirvStage::TessEval) return TessInput(in);
        if (stage_ == SpirvStage::Geometry) {
            if (addr == 0x60) return ToU32(Op(OpLoad, m.I32(), {primitive_id_}), m.I32());
            const u32 vtx = val_.at(in.args[0]);
            const u32 nv = iface_.geometry_input_vertices;
            const u32 idx = Op(OpSelect, m.U32(), {Op(OpULessThan, m.Bool(), {vtx, m.ConstU(nv)}), vtx, m.ConstU(nv - 1)}); // in bounds
            u32 ptr;
            if (addr >= 0x70 && addr < 0x80) ptr = Op(OpAccessChain, m.Ptr(ScInput, m.F32()), {gs_position_, idx, m.ConstU((addr - 0x70) / 4)});
            else ptr = Op(OpAccessChain, m.Ptr(ScInput, m.F32()), {in_var_.at(addr), idx});
            return ToU32(Op(OpLoad, m.F32(), {ptr}), m.F32());
        }
        if (stage_ == SpirvStage::Fragment && addr == 0x60) return ToU32(Op(OpLoad, m.I32(), {primitive_id_}), m.I32());
        if (stage_ == SpirvStage::Fragment && (addr == 0x64 || addr == 0x68)) return ToU32(Op(OpLoad, m.I32(), {addr == 0x64 ? layer_ : viewport_}), m.I32());
        if (addr == 0x2E0 || addr == 0x2E4) {
            u32 c = Op(OpCompositeExtract, m.F32(), {Op(OpLoad, m.Vec(m.F32(), 2), {point_coord_}), (addr - 0x2E0) / 4});
            if (addr == 0x2E4 && iface_.point_origin_bottom) c = Op(OpFSub, m.F32(), {m.ConstF(1.0f), c});
            return c;
        }
        if (addr == 0x3FC) return Op(OpSelect, m.U32(), {Op(OpLoad, m.Bool(), {front_facing_}), m.ConstU(0xFFFFFFFFu), m.ConstU(0)});
        if (kind == ir::InFragCoord) {
            const u32 vec = Op(OpLoad, m.Vec(m.F32(), 4), {frag_coord_});
            return Op(OpCompositeExtract, m.F32(), {vec, (addr - 0x70) / 4});
        }
        if (in.aux & ir::InOffset) {
            caps_.insert(CapInterpolationFunction);
            const u32 it = m.I32(), o = val_.at(in.args[0]);
            auto part = [&](u32 bits) { return Op(OpFMul, m.F32(), {Op(OpConvertSToF, m.F32(), {Op(OpShiftRightArithmetic, it, {Op(OpBitcast, it, {bits}), m.ConstU(16)})}), m.ConstF(1.0f / 4096)}); };
            const u32 x = part(Op(OpShiftLeftLogical, m.U32(), {o, m.ConstU(16)})), y = part(o);
            return Ext(GlslInterpolateAtOffset, m.F32(), {in_var_.at(addr), Vector(m.F32(), {x, y})});
        }
        if ((in.aux & ir::InCentroid) && !(p_.inputs.at(addr) & ir::InCentroid)) { // the program also reads it at the pixel's centre
            caps_.insert(CapInterpolationFunction);
            return Ext(GlslInterpolateAtCentroid, m.F32(), {in_var_.at(addr)});
        }
        const u32 f = Op(OpLoad, m.F32(), {in_var_.at(addr)});
        return kind == ir::InRaw ? ToU32(f, m.F32()) : f;
    }
    // A geometry program that lets its primitive through: what it writes itself is kept until its end, and goes to every vertex.
    bool PassesThrough() const { return stage_ == SpirvStage::Geometry && p_.header.passes_through; }
    void PassThrough() {
        Module& m = m_;
        const u32 nv = iface_.geometry_input_vertices, f32 = m.F32();
        for (u32 v = 0; v < nv; ++v) {
            if ((nv == 4 && (v == 0 || v == 3)) || (nv == 6 && (v & 1))) continue; // (the neighbours are not part of it)
            for (const u32 addr : passed_) {
                const u32 ptr = addr < 0x80 ? Op(OpAccessChain, m.Ptr(ScInput, f32), {gs_position_, m.ConstU(v), m.ConstU((addr - 0x70) / 4)}) : Op(OpAccessChain, m.Ptr(ScInput, f32), {in_var_.at(addr), m.ConstU(v)});
                OutputNow(addr, ToU32(Op(OpLoad, f32, {ptr}), f32));
            }
            for (const auto& [addr, var] : kept_) OutputNow(addr, Op(OpLoad, m.U32(), {var}));
            RegisterPointSize();
            FinishPosition();
            m.Put(m.body, OpEmitVertex, {});
        }
        m.Put(m.body, OpEndPrimitive, {});
    }
    void Output(u32 addr, u32 value) {
        if (const auto it = kept_.find(addr); it != kept_.end()) m_.Put(m_.body, OpStore, {it->second, value});
        else OutputNow(addr, value);
    }
    void OutputNow(u32 addr, u32 value) {
        Module& m = m_;
        for (auto [a, v] : mirror_) if (a == addr) m.Put(m.body, OpStore, {v, Op(OpBitcast, m.F32(), {value})});
        if (addr == 0x64 && iface_.ignore_layer) return;
        if (addr == 0x64 || addr == 0x68) { m.Put(m.body, OpStore, {addr == 0x64 ? layer_ : viewport_, Op(OpBitcast, m.I32(), {value})}); return; }
        u32 f = Op(OpBitcast, m.F32(), {value});
        const u32 fp = m.Ptr(OutClass(), m.F32());
        u32 ptr;
        if (addr >= 0x70 && addr < 0x80) ptr = Op(OpAccessChain, fp, {position_, m.ConstU((addr - 0x70) / 4)});
        else if (addr == 0x6C) ptr = point_size_;
        else if (addr >= 0x2C0 && addr < 0x2E0) {
            if (!iface_.clip_planes) return; // (transform feedback has its copy already)
            if (!(iface_.clip_planes >> ((addr - 0x2C0) / 4) & 1)) { // a plane that is off clips nothing
                if (iface_.clip_z && clip_z_index_ == (addr - 0x2C0) / 4) return;
                f = m.ConstF(0.0f);
            }
            ptr = Op(OpAccessChain, fp, {clip_var_, m.ConstU((addr - 0x2C0) / 4)});
        }
        else ptr = out_var_.at(addr);
        m.Put(m.body, OpStore, {ptr, f});
    }

    // An atomic on a 32-bit word; the old value. The wrapping increment and decrement and the float
    // addition, which SPIR-V 1.3 does not have, are compare-and-swap loops.
    u32 Atomic(u32 ptr, u32 scope, u32 op, u32 value, u32 swap) {
        Module& m = m_;
        const u32 ut = m.U32(), bt = m.Bool(), ft = m.F32(), s = m.ConstU(scope), none = m.ConstU(0);
        static const u32 ops[] = {OpAtomicIAdd, OpAtomicSMin, OpAtomicUMin, OpAtomicSMax, OpAtomicUMax, OpAtomicAnd, OpAtomicOr, OpAtomicXor, OpAtomicExchange};
        if (op <= ir::AtomExch) return Op(ops[op], ut, {ptr, s, none, value});
        if (op == ir::AtomCas) return Op(OpAtomicCompareExchange, ut, {ptr, s, none, none, swap, value});
        const u32 head = m.Id(), body = m.Id(), cont = m.Id(), done = m.Id();
        m.Put(m.body, OpStore, {cas_tmp_, Op(OpAtomicLoad, ut, {ptr, s, none})});
        m.Put(m.body, OpBranch, {head});
        m.Put(m.body, OpLabel, {head});
        m.Put(m.body, OpLoopMerge, {done, cont, 0});
        m.Put(m.body, OpBranch, {body});
        m.Put(m.body, OpLabel, {body});
        const u32 old = Op(OpLoad, ut, {cas_tmp_});
        u32 next;
        if (op == ir::AtomInc) next = Op(OpSelect, ut, {Op(OpUGreaterThanEqual, bt, {old, value}), none, Op(OpIAdd, ut, {old, m.ConstU(1)})});
        else if (op == ir::AtomDec) next = Op(OpSelect, ut, {Op(OpLogicalOr, bt, {Op(OpIEqual, bt, {old, none}), Op(OpUGreaterThan, bt, {old, value})}), value, Op(OpISub, ut, {old, m.ConstU(1)})});
        else next = Op(OpBitcast, ut, {Exact(Op(OpFAdd, ft, {Op(OpBitcast, ft, {old}), Op(OpBitcast, ft, {value})}))});
        const u32 seen = Op(OpAtomicCompareExchange, ut, {ptr, s, none, none, next, old});
        m.Put(m.body, OpStore, {cas_tmp_, seen});
        const u32 ok = Op(OpIEqual, bt, {seen, old});
        m.Put(m.body, OpBranch, {cont});
        m.Put(m.body, OpLabel, {cont});
        m.Put(m.body, OpBranchConditional, {ok, done, head});
        m.Put(m.body, OpLabel, {done});
        return Op(OpLoad, ut, {cas_tmp_});
    }
    u32 ConstantWord(u32 slot, u32 addr) { // the aligned word; offsets of 0x10000 and above read 0 (never out of the array)
        Module& m = m_;
        const u32 ut = m.U32(), vec = m.Vec(ut, 4);
        const u32 idx = Op(OpBitwiseAnd, ut, {Op(OpShiftRightLogical, ut, {addr, m.ConstU(4)}), m.ConstU(0xFFF)});
        const u32 comp = Op(OpBitwiseAnd, ut, {Op(OpShiftRightLogical, ut, {addr, m.ConstU(2)}), m.ConstU(3)});
        const u32 ptr = Op(OpAccessChain, m.Ptr(ScUniform, vec), {cbuf_var_.at(slot), m.ConstU(0), idx});
        const u32 w = Op(OpVectorExtractDynamic, ut, {Op(OpLoad, vec, {ptr}), comp});
        return Op(OpSelect, ut, {Op(OpULessThan, m.Bool(), {addr, m.ConstU(0x10000)}), w, m.ConstU(0)});
    }

    bool Block(const ir::Block& blk, std::string&) {
        Module& m = m_;
        last_page_ = {};
        const u32 ut = m.U32(), ft = m.F32(), bt = m.Bool();
        for (u32 id : blk.code) {
            const ir::Inst& in = p_.insts[id];
            auto A = [&](int k) { return val_.at(in.args[k]); };
            const u32 t = TypeOf(in.type);
            u32 v = 0;
            using O = ir::Opcode;
            u32 guard_merge = 0;
            const bool guard_result = in.guarded && in.type != ir::Type::Void;
            if (in.guarded) { // a branch around the instruction
                const u32 then = m.Id();
                guard_merge = m.Id();
                if (guard_result) m.Put(m.body, OpStore, {guard_tmp_, m.ConstU(0)});
                m.Put(m.body, OpSelectionMerge, {guard_merge, 0});
                m.Put(m.body, OpBranchConditional, {A(in.nargs - 1), then, guard_merge});
                m.Put(m.body, OpLabel, {then});
            }
            switch (in.op) {
            case O::Imm:
                v = in.type == ir::Type::U1 ? m.ConstB(in.imm != 0) : m.Const(t, in.imm);
                break;
            case O::GetReg:
                v = in.imm == 255 ? m.ConstU(0) : Op(OpLoad, ut, {reg_var_.at(in.imm)});
                break;
            case O::SetReg:
                if (in.imm != 255) m.Put(m.body, OpStore, {reg_var_.at(in.imm), A(0)});
                break;
            case O::GetPred:
                v = in.imm == 7 ? m.ConstB(true) : Op(OpLoad, bt, {pred_var_.at(in.imm)});
                break;
            case O::SetPred:
                if (in.imm != 7) m.Put(m.body, OpStore, {pred_var_.at(in.imm), A(0)});
                break;
            case O::GetCbuf:
                if (base_vertex_ && in.nargs == 1 && p_.insts[in.args[0]].op == O::Imm) // (what the console's macro would have put there)
                    if (const u32 at = in.imm << 16 | (p_.insts[in.args[0]].imm & 0xFFFF); at == iface_.base_vertex_word || at == iface_.base_instance_word) {
                        v = Op(OpBitcast, ut, {Op(OpLoad, m.I32(), {at == iface_.base_vertex_word ? base_vertex_ : base_instance_})});
                        break;
                    }
                if (in.nargs > 1) { // the slot is computed: a choice among the ones it can be
                    v = m.ConstU(0);
                    for (u32 k = in.imm; k < p_.cbufs_used.size(); ++k)
                        if (p_.cbufs_used[k]) v = Op(OpSelect, ut, {Op(OpIEqual, bt, {A(1), m.ConstU(k - in.imm)}), ConstantWord(k, A(0)), v});
                } else {
                    v = ConstantWord(in.imm, A(0));
                }
                break;
            case O::GetInput: v = Input(in); break;
            case O::SetOutput:
                if (stage_ == SpirvStage::TessControl) TessOutput(in);
                else Output(in.imm, A(0));
                break;
            case O::Barrier:
                if (stage_ == SpirvStage::TessControl) m.Put(m.body, OpControlBarrier, {m.ConstU(ScopeWorkgroup), m.ConstU(ScopeInvocation), m.ConstU(0)});
                else // compute (BAR.SYNC): the thread block waits, and its shared memory writes become visible (AcquireRelease | WorkgroupMemory)
                    m.Put(m.body, OpControlBarrier, {m.ConstU(ScopeWorkgroup), m.ConstU(ScopeWorkgroup), m.ConstU(0x108)});
                break;
            // NoContraction: each Maxwell operation rounds once, exactly where the program says;
            // without it drivers may fuse a multiply and an add or reassociate (Mesa's NIR does)
            case O::FAdd: v = Exact(Op(OpFAdd, ft, {A(0), A(1)})); break;
            case O::FMul: v = Exact(Op(OpFMul, ft, {A(0), A(1)})); break;
            case O::FFma: v = Exact(Ext(GlslFma, ft, {A(0), A(1), A(2)})); break;
            case O::FMin: v = Exact(Ext(GlslNMin, ft, {A(0), A(1)})); break; // exact: keeps signed zeros through driver optimisation
            case O::FMax: v = Exact(Ext(GlslNMax, ft, {A(0), A(1)})); break;
            case O::FNeg: v = SignBit(A(0), false); break;
            case O::FAbs: v = SignBit(A(0), true); break;
            case O::FSaturate: {
                const u32 pos = Op(OpFOrdGreaterThan, bt, {A(0), m.ConstF(0.0f)});
                v = Op(OpSelect, ft, {pos, Exact(Ext(GlslNMin, ft, {A(0), m.ConstF(1.0f)})), m.ConstF(0.0f)});
                break;
            }
            case O::FRcp: v = Exact(Op(OpFDiv, ft, {m.ConstF(1.0f), A(0)})); break;
            case O::FRsq: v = Ext(GlslInverseSqrt, ft, {A(0)}); break;
            case O::FLog2: v = Ext(GlslLog2, ft, {A(0)}); break;
            case O::FSqrt: v = Ext(GlslSqrt, ft, {A(0)}); break;
            case O::FSin: v = Ext(GlslSin, ft, {A(0)}); break;
            case O::FCos: v = Ext(GlslCos, ft, {A(0)}); break;
            case O::FExp2: v = Ext(GlslExp2, ft, {A(0)}); break;
            case O::FCmp: v = Fcmp(in.imm, A(0), A(1)); break;
            case O::IAdd: v = Op(OpIAdd, ut, {A(0), A(1)}); break;
            case O::INeg: v = Op(OpSNegate, ut, {A(0)}); break;
            case O::And: v = Op(OpBitwiseAnd, ut, {A(0), A(1)}); break;
            case O::Or: v = Op(OpBitwiseOr, ut, {A(0), A(1)}); break;
            case O::Xor: v = Op(OpBitwiseXor, ut, {A(0), A(1)}); break;
            case O::Not: v = Op(OpNot, ut, {A(0)}); break;
            case O::Shl: v = Shift(OpShiftLeftLogical, A(0), A(1)); break;
            case O::ShrU: v = Shift(OpShiftRightLogical, A(0), A(1)); break;
            case O::ShrS: v = Shift(OpShiftRightArithmetic, A(0), A(1)); break;
            case O::ICmp: v = Icmp(in.imm, A(0), A(1)); break;
            case O::IMul: v = Op(OpIMul, ut, {A(0), A(1)}); break;
            case O::Popc: v = Op(OpBitCount, ut, {A(0)}); break;
            case O::FindMsb: v = Op(OpBitcast, ut, {Ext(in.imm ? GlslFindSMsb : GlslFindUMsb, m.I32(), {Op(OpBitcast, m.I32(), {A(0)})})}); break;
            case O::CvtSToF: v = Op(OpConvertSToF, ft, {Op(OpBitcast, m.I32(), {A(0)})}); break;
            case O::CvtUToF: v = Op(OpConvertUToF, ft, {A(0)}); break;
            case O::CvtFToS: { // saturating, NaN -> 0 (SPIR-V's conversion is undefined out of range)
                const u32 x = A(0);
                const u32 cl = Exact(Ext(GlslNMin, ft, {Exact(Ext(GlslNMax, ft, {x, m.ConstF(-2147483648.0f)})), m.ConstF(2147483520.0f)}));
                const u32 c = Op(OpBitcast, ut, {Op(OpConvertFToS, m.I32(), {cl})});
                const u32 hi = Op(OpSelect, ut, {Op(OpFOrdGreaterThanEqual, bt, {x, m.ConstF(2147483648.0f)}), m.ConstU(0x7FFFFFFF), c});
                v = Op(OpSelect, ut, {Op(OpIsNan, bt, {x}), m.ConstU(0), hi});
                break;
            }
            case O::CvtFToU: {
                const u32 x = A(0);
                const u32 cl = Exact(Ext(GlslNMin, ft, {Exact(Ext(GlslNMax, ft, {x, m.ConstF(0.0f)})), m.ConstF(4294967040.0f)}));
                const u32 c = Op(OpConvertFToU, ut, {cl});
                const u32 hi = Op(OpSelect, ut, {Op(OpFOrdGreaterThanEqual, bt, {x, m.ConstF(4294967296.0f)}), m.ConstU(0xFFFFFFFF), c});
                v = Op(OpSelect, ut, {Op(OpIsNan, bt, {x}), m.ConstU(0), hi});
                break;
            }
            case O::FRound: {
                static const u32 fn[4] = {GlslRoundEven, GlslFloor, GlslCeil, GlslTrunc};
                v = Exact(Ext(fn[in.imm & 3], ft, {A(0)}));
                break;
            }
            case O::BitcastToF32: v = Op(OpBitcast, ft, {A(0)}); break;
            case O::BitcastToU32: v = Op(OpBitcast, ut, {A(0)}); break;
            case O::Select: v = Op(OpSelect, t, {A(0), A(1), A(2)}); break;
            case O::LAnd: v = Op(OpLogicalAnd, bt, {A(0), A(1)}); break;
            case O::LOr: v = Op(OpLogicalOr, bt, {A(0), A(1)}); break;
            case O::LXor: v = Op(OpLogicalNotEqual, bt, {A(0), A(1)}); break;
            case O::LNot: v = Op(OpLogicalNot, bt, {A(0)}); break;
            case O::HalfToF32: v = Op(OpCompositeExtract, ft, {Ext(GlslUnpackHalf2x16, m.Vec(ft, 2), {A(0)}), in.imm ? 1u : 0u}); break;
            case O::F32ToHalf: v = Ext(GlslPackHalf2x16, ut, {Op(OpCompositeConstruct, m.Vec(ft, 2), {A(0), m.ConstF(0.0f)})}); break;
            case O::FDeriv: caps_.insert(CapDerivativeControl); v = Op(in.imm ? OpDPdyFine : OpDPdxFine, ft, {A(0)}); break;
            case O::IMulHi: {
                const u32 st = m.Struct({ut, ut}, 0x1000); // the extended multiply's result type
                v = Op(OpCompositeExtract, ut, {Op(in.imm ? OpSMulExtended : OpUMulExtended, st, {A(0), A(1)}), 1});
                break;
            }
            case O::Wide: v = Wide(in, A); break;
            case O::WideCmp: v = Fcmp(in.imm, Double(A(0), A(1)), Double(A(2), A(3))); break;
            case O::LoadLocal: case O::StoreLocal: {
                const u32 w = Op(OpShiftRightLogical, ut, {A(0), m.ConstU(2)});
                const u32 in_range = Op(OpULessThan, bt, {w, m.ConstU(local_words_)});
                const u32 idx = Op(OpSelect, ut, {in_range, w, m.ConstU(local_words_)});
                const u32 ptr = Op(OpAccessChain, m.Ptr(ScFunction, ut), {local_var_, idx});
                if (in.op == O::StoreLocal) m.Put(m.body, OpStore, {ptr, A(1)});
                else v = Op(OpSelect, ut, {in_range, Op(OpLoad, ut, {ptr}), m.ConstU(0)});
                break;
            }
            case O::LoadShared: {
                const u32 w = Op(OpShiftRightLogical, ut, {A(0), m.ConstU(2)});
                const u32 in_range = Op(OpULessThan, bt, {w, m.ConstU(shared_words_)});
                const u32 idx = Op(OpSelect, ut, {in_range, w, m.ConstU(0)}); // word 0 always exists
                const u32 ptr = Op(OpAccessChain, m.Ptr(ScWorkgroup, ut), {shared_var_, idx});
                v = Op(OpSelect, ut, {in_range, Op(OpLoad, ut, {ptr}), m.ConstU(0)});
                break;
            }
            case O::StoreShared: case O::SharedAtomic: { // only in range: a branch around the access
                const u32 w = Op(OpShiftRightLogical, ut, {A(0), m.ConstU(2)});
                const u32 in_range = Op(OpULessThan, bt, {w, m.ConstU(shared_words_)});
                const bool atomic = in.op == O::SharedAtomic;
                if (atomic) m.Put(m.body, OpStore, {shared_tmp_, m.ConstU(0)});
                const u32 then = m.Id(), merge = m.Id();
                m.Put(m.body, OpSelectionMerge, {merge, 0});
                m.Put(m.body, OpBranchConditional, {in_range, then, merge});
                m.Put(m.body, OpLabel, {then});
                const u32 ptr = Op(OpAccessChain, m.Ptr(ScWorkgroup, ut), {shared_var_, w});
                if (!atomic) m.Put(m.body, OpStore, {ptr, A(1)});
                else {
                    m.Put(m.body, OpStore, {shared_tmp_, Atomic(ptr, ScopeWorkgroup, in.imm, A(1), in.imm == ir::AtomCas ? A(2) : 0)});
                }
                m.Put(m.body, OpBranch, {merge});
                m.Put(m.body, OpLabel, {merge});
                if (atomic) v = Op(OpLoad, ut, {shared_tmp_});
                break;
            }
            case O::GetSpecial: v = Special(in.imm); break;
            case O::StageLoad: v = StageWord(in.imm, A(0)); break;
            case O::StageStore: StageStoreWord(in.imm, A(0), A(1)); break;
            case O::ImageParam: v = ImageWord(in.imm >> 4, in.imm & 15); break;
            // an address in no range goes to the scratch area: stores there are dropped, and loads and
            // atomics there give 0 (the scratch area is never read back)
            case O::GlobalLoad: {
                u32 miss = 0;
                const u32 ptr = GlobalPointer(id, A(0), A(1), &miss);
                const u32 raw = m.Id();
                m.Put(m.body, OpLoad, {ut, raw, ptr, MemAligned, 4});
                v = Op(OpSelect, ut, {miss, m.ConstU(0), raw});
                break;
            }
            case O::GlobalStore: m.Put(m.body, OpStore, {GlobalPointer(id, A(0), A(1)), A(2), MemAligned, 4}); break;
            case O::GlobalAtomic: {
                u32 miss = 0;
                const u32 ptr = GlobalPointer(id, A(0), A(1), &miss);
                v = Op(OpSelect, ut, {miss, m.ConstU(0), Atomic(ptr, ScopeDevice, in.imm, A(2), in.imm == ir::AtomCas ? A(3) : 0)});
                break;
            }
            case O::MemoryBarrier: { // AcquireRelease over the memory the program can share
                u32 sem = 0x8 | 0x40 | 0x800; // uniform (buffers), image
                if (stage_ == SpirvStage::Compute) sem |= 0x100; // workgroup
                m.Put(m.body, OpMemoryBarrier, {m.ConstU(in.imm || stage_ != SpirvStage::Compute ? ScopeDevice : ScopeWorkgroup), m.ConstU(sem)});
                break;
            }
            case O::Ballot:
                v = BallotOf(A(0));
                break;
            case O::Shuffle:
                caps_.insert(CapGroupNonUniform);
                caps_.insert(in.imm ? CapGroupNonUniformQuad : CapGroupNonUniformShuffle);
                v = in.imm ? Op(OpGroupNonUniformQuadSwap, ut, {m.ConstU(ScopeSubgroup), A(0), m.ConstU(in.imm - 1)})
                           : Op(OpGroupNonUniformShuffle, ut, {m.ConstU(ScopeSubgroup), A(0), !iface_.wide_lanes ? A(1) : Op(OpBitwiseOr, ut, {Op(OpBitwiseAnd, ut, {A(1), m.ConstU(31)}), Op(OpBitwiseAnd, ut, {Invocation(), m.ConstU(~31u)})})});
                break;
            case O::Vote: { // over the device's subgroup: a guest warp is 32 threads, the device's may be another size
                if (iface_.wide_lanes) {
                    const u32 yes = BallotOf(A(0)), none = Op(OpIEqual, bt, {yes, m.ConstU(0)});
                    if (in.imm == 1) { v = Op(OpLogicalNot, bt, {none}); break; }
                    v = Op(OpIEqual, bt, {yes, BallotOf(m.ConstB(true))}); // all; or none, when the threads are to agree
                    if (in.imm != 0) v = Op(OpLogicalOr, bt, {v, none});
                    break;
                }
                caps_.insert(CapGroupNonUniform);
                caps_.insert(CapGroupNonUniformVote);
                v = Op(in.imm == 0 ? OpGroupNonUniformAll : in.imm == 1 ? OpGroupNonUniformAny : OpGroupNonUniformAllEqual, bt, {m.ConstU(ScopeSubgroup), A(0)});
                break;
            }
            case O::EmitVertex: RegisterPointSize(); FinishPosition(); m.Put(m.body, OpEmitVertex, {}); break;
            case O::EndPrimitive: m.Put(m.body, OpEndPrimitive, {}); break;
            case O::Tex: v = Texture(in); break;
            case O::TexComp: v = Op(OpBitcast, ut, {Op(OpCompositeExtract, ft, {A(0), in.imm & 3})}); break;
            }
            if (in.guarded) {
                if (guard_result) m.Put(m.body, OpStore, {guard_tmp_, v});
                m.Put(m.body, OpBranch, {guard_merge});
                m.Put(m.body, OpLabel, {guard_merge});
                if (guard_result) v = Op(OpLoad, ut, {guard_tmp_});
            }
            if (v) val_[id] = v;
        }
        return true;
    }
    // Leaves the index of the next block in pc_var_.
    bool NextBlock(const ir::Block& blk, std::string& error) {
        Module& m = m_;
        const u32 ut = m.U32();
        auto index = [&](u32 offset, u32& out) {
            auto it = block_index_.find(offset);
            if (it == block_index_.end()) { error = "no block at offset " + std::to_string(offset); return false; }
            out = m.ConstU(it->second);
            return true;
        };
        using E = shader::Block::End;
        u32 next = 0, taken = 0;
        switch (blk.end) {
        case E::Exit: next = m.ConstU(kExitPc); break;
        case E::Kill: next = m.ConstU(kKillPc); break;
        case E::Jump: if (!index(blk.target, next)) return false; break;
        case E::Fallthrough: if (!index(blk.fallthrough, next)) return false; break;
        case E::Switch: { // a jump table: the block of the case whose value the register holds
            next = m.ConstU(kExitPc);
            if (blk.has_fallthrough && !index(blk.fallthrough, next)) return false;
            for (auto [value, to] : blk.cases) {
                if (!index(to, taken)) return false;
                next = Op(OpSelect, ut, {Op(OpIEqual, m.Bool(), {val_.at(blk.cond), m.ConstU(value)}), taken, next});
            }
            break;
        }
        case E::CondJump: case E::CondExit: case E::CondKill: {
            u32 other;
            if (!index(blk.fallthrough, other)) return false;
            if (blk.end == E::CondJump) { if (!index(blk.target, taken)) return false; }
            else taken = m.ConstU(blk.end == E::CondExit ? kExitPc : kKillPc);
            next = Op(OpSelect, ut, {val_.at(blk.cond), taken, other});
            break;
        }
        }
        m.Put(m.body, OpStore, {pc_var_, next});
        return true;
    }
};

} // namespace

SpirvResult EmitSpirv(const ir::Program& p, SpirvStage stage, DenormMode denorm, const StageInterface* iface) {
    if (!p.Translated()) return {{}, "the program was not translated: " + p.unsupported[0].what};
    if (p.blocks.empty()) return {{}, "empty program"};
    const bool graphics = stage != SpirvStage::TestCompute && stage != SpirvStage::Compute;
    if (graphics != p.has_header) return {{}, "stage does not match the program (graphics programs need a shader header)"};
    if (stage == SpirvStage::Compute && iface) {
        const u32* b = iface->compute_block;
        // a block with no threads is the guest's error; sizes the device cannot run are refused by the
        // renderer against its limits (gpu/vk/limits.h), not here
        if (!b[0] || !b[1] || !b[2]) return {{}, "a compute block with no threads (guest error)"};
    }
    if (stage == SpirvStage::Vertex && p.header.shader_type != ShaderType::Vertex) return {{}, "not a vertex program"};
    if (stage == SpirvStage::Fragment && p.header.shader_type != ShaderType::Pixel) return {{}, "not a pixel program"};
    if (stage == SpirvStage::Geometry && p.header.shader_type != ShaderType::Geometry) return {{}, "not a geometry program"};
    if (stage == SpirvStage::TessControl && p.header.shader_type != ShaderType::TessellationInit) return {{}, "not a tessellation control program"};
    if (stage == SpirvStage::TessEval && p.header.shader_type != ShaderType::Tessellation) return {{}, "not a tessellation evaluation program"};
    return Emitter(p, stage, denorm, iface ? *iface : StageInterface{}).Run();
}

std::string CheckSpirvStructure(const std::vector<u32>& w) {
    if (w.size() < 5 || w[0] != 0x07230203u) return "bad header";
    const u32 bound = w[3];
    if (bound > 1u << 22) return "too many ids";
    std::vector<bool> defined(bound);
    // opcodes whose result id is operand 0 (types, labels, ext import, decoration-free globals) or operand 1
    static const std::set<u32> result_first = {OpExtInstImport, OpTypeVoid, OpTypeBool, OpTypeInt, OpTypeFloat, OpTypeVector,
                                               OpTypeArray, OpTypeRuntimeArray, OpTypeStruct, OpTypePointer, OpTypeFunction, OpLabel, OpTypeImage, OpTypeSampledImage};
    static const std::set<u32> no_result = {OpEmitMeshTasks, OpSetMeshOutputs, OpDebugName, OpExtension, OpKill, OpUnreachable, OpEmitVertex, OpEndPrimitive, OpControlBarrier, OpMemoryBarrier, OpReturnValue, OpMemoryModel, OpEntryPoint, OpExecutionMode, OpCapability, OpFunctionEnd, OpStore,
                                            OpDecorate, OpMemberDecorate, OpLoopMerge, OpSelectionMerge, OpBranch,
                                            OpBranchConditional, OpSwitch, OpReturn};
    // what is looked up at every word: by number (the opcodes used here are all below)
    struct Kinds {
        enum : u32 { kOps = 1024 };
        std::vector<u8> of = std::vector<u8>(kOps);
        Kinds() { for (u32 o : result_first) of[o] = 1; for (u32 o : no_result) if (o < kOps) of[o] = 2; }
    };
    static const Kinds kinds;
    std::set<std::vector<u32>> decorations;
    for (size_t k = 5; k < w.size();) {
        const u32 n = w[k] >> 16, op = w[k] & 0xFFFF;
        if (n == 0 || k + n > w.size()) return "bad instruction length at word " + std::to_string(k);
        if (op == OpDecorate || op == OpMemberDecorate) { // the same decoration twice on one id (or member) is invalid
            std::vector<u32> key(w.begin() + static_cast<long>(k), w.begin() + static_cast<long>(k) + (op == OpDecorate ? 3 : 4));
            if (!decorations.insert(key).second) return "decoration repeated at word " + std::to_string(k);
        }
        if (const u8 kind = op < Kinds::kOps ? kinds.of[op] : op == OpEmitMeshTasks || op == OpSetMeshOutputs ? u8{2} : u8{0}; kind != 2) {
            const size_t at = kind == 1 ? 1 : 2;
            if (at >= n) return "missing result id at word " + std::to_string(k);
            const u32 id = w[k + at];
            if (id == 0 || id >= bound) return "result id out of bound at word " + std::to_string(k);
            if (defined[id]) return "result id " + std::to_string(id) + " defined twice";
            defined[id] = true;
        }
        k += n;
    }
    return {};
}

} // namespace nexus::gpu::shader
