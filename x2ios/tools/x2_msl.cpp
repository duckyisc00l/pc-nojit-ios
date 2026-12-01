// Build-time MSL emitter for X2IOS offline shaders.
//
// Reads SPIR-V produced by vkd3d-shader and emits MSL with the conventions the
// runtime expects:
//   * native texture buffers (texture_buffer<T>) for structured/raw SRVs;
//   * non-builtin fragment inputs padded to vec4, because D3D links VS/PS by
//     register + component mask while Metal requires identical member types.
//     Vertex outputs are widened by tools/spirv_pad_io.py before this runs.
//
// Usage: x2_msl <input.spv> <output.metal> [--msl-version N]
#include "spirv_msl.hpp"
#include "spirv_cross.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <regex>
#include <string>
#include <vector>

using namespace spirv_cross;

static bool composite_type(const SPIRType &type)
{
    return !type.array.empty() || type.columns > 1 || type.basetype == SPIRType::Struct;
}

// Metal links VS outputs to PS inputs by user location and full member type.
// D3D allows a narrow mask (o3.xy), which vkd3d types as float2.  The MSL
// input struct is padded through add_msl_shader_input; vertex outputs are
// widened here, after SPIRV-Cross has emitted the stage-out struct.  SPIRV-Cross
// itself only honours vecsize for inputs and fragment attachments, so the
// output side is a textual rewrite of a machine-generated file.
static void widen_vertex_outputs(std::string &msl)
{
    struct Member { std::string name, base; int width; };
    std::vector<Member> members;

    // Pass 1: widen `baseN name [[user(locnX)]];` members and remember them.
    static const std::regex decl(
        R"(^(\s*)(float|int|uint|half)([1-4]?)(\s+)([A-Za-z_][A-Za-z0-9_]*)(\s+\[\[user\(locn[0-9]+\)\]\];.*)$)");
    bool in_out = false;
    size_t pos = 0;
    while (pos <= msl.size()) {
        size_t end = msl.find('\n', pos);
        if (end == std::string::npos)
            end = msl.size();
        std::string line = msl.substr(pos, end - pos);
        bool trailing = end < msl.size();
        if (line.rfind("struct main0_out", 0) == 0)
            in_out = true;
        else if (in_out && line == "};")
            in_out = false;
        else if (in_out) {
            std::smatch m;
            if (std::regex_match(line, m, decl)) {
                std::string base = m[2].str();
                int width = m[3].str().empty() ? 1 : std::stoi(m[3].str());
                if (width < 4) {
                    members.push_back({m[5].str(), base, width});
                    line = m[1].str() + base + "4" + m[4].str() + m[5].str() + m[6].str();
                    msl.replace(pos, end - pos, line);
                    end = pos + line.size();
                }
            }
        }
        pos = end + (trailing ? 1 : 0);
        if (!trailing)
            break;
    }
    if (members.empty())
        return;

    // Pass 2: `out.name = expr;` now stores into a 4-component member; pad the
    // narrow expression.  Component stores (`out.name.x = ...`) stay as they are.
    for (const auto &mbr : members) {
        const std::string zero = mbr.base == "float" || mbr.base == "half" ? "0.0"
                               : mbr.base == "uint" ? "0u" : "0";
        std::regex assign("^(\\s*)out\\." + mbr.name + "(\\s*=\\s*)(.*);(\\s*)$");
        std::string src = msl, dst;
        dst.reserve(src.size() + 64);
        size_t p = 0;
        std::smatch m;
        while (p <= src.size()) {
            size_t e = src.find('\n', p);
            if (e == std::string::npos)
                e = src.size();
            std::string line = src.substr(p, e - p);
            if (std::regex_match(line, m, assign)) {
                std::string lhs = m[1].str() + "out." + mbr.name + m[2].str();
                std::string rhs = m[3].str();
                std::string call = mbr.base + "4(" + rhs;
                for (int i = mbr.width; i < 4; i++)
                    call += ", " + zero;
                call += ")";
                line = lhs + call + ";" + m[4].str();
            }
            dst += line;
            if (e < src.size())
                dst += '\n';
            p = e + 1;
        }
        msl.swap(dst);
    }
}

static const char *stage_name(spv::ExecutionModel model)
{
    switch (model) {
    case spv::ExecutionModelVertex: return "vs";
    case spv::ExecutionModelFragment: return "ps";
    case spv::ExecutionModelGLCompute: return "cs";
    case spv::ExecutionModelGeometry: return "gs";
    case spv::ExecutionModelTessellationControl: return "hs";
    case spv::ExecutionModelTessellationEvaluation: return "ds";
    default: return "?";
    }
}

static const char *dim_name(spv::Dim dim)
{
    switch (dim) {
    case spv::Dim1D: return "1d";
    case spv::Dim2D: return "2d";
    case spv::Dim3D: return "3d";
    case spv::DimCube: return "cube";
    case spv::DimBuffer: return "buffer";
    default: return "?";
    }
}

static const char *sampled_name(CompilerMSL &compiler, const SPIRType &image_type)
{
    const auto &type = compiler.get_type(image_type.image.type);
    switch (type.basetype) {
    case SPIRType::Float: return "float";
    case SPIRType::Int: return "int";
    case SPIRType::UInt: return "uint";
    default: return "";
    }
}

// SPIRV-Cross emits depth2d<...> when it detects comparison sampling, which is
// more reliable than OpTypeImage's Depth operand (vkd3d leaves it as 2 for
// shadow samplers and marks comparison only in the image operands).
static bool depth_msl_type(const std::string &msl, const std::string &name)
{
    // SPIRV-Cross emits spvDepthCast(name) when it turns a texture into a
    // depth texture for sample_compare, or declares the parameter as depth*.
    if (msl.find("spvDepthCast(" + name + ")") != std::string::npos)
        return true;
    static const std::regex re(R"(\bdepth[A-Za-z0-9_]*<[^>]*>\s+([A-Za-z_][A-Za-z0-9_]*)\s+\[\[texture\()");
    for (auto it = std::sregex_iterator(msl.begin(), msl.end(), re);
         it != std::sregex_iterator(); ++it)
        if ((*it)[1].str() == name)
            return true;
    return false;
}

// Reflection consumed by tools/shader_pack.py to build the runtime's ABI 2
// metadata.  Resource names are vkd3d's D3D register names (cb8_8, t26, s0).
static void write_reflection(CompilerMSL &compiler, const std::string &msl, const char *path)
{
    FILE *f = std::fopen(path, "wb");
    if (!f)
        return;
    auto resources = compiler.get_shader_resources();
    bool first = true;
    std::fprintf(f, "{\"stage\":\"%s\",\"entry\":\"main0\",\"bindings\":[",
                 stage_name(compiler.get_execution_model()));
    auto begin = [&]() { std::fprintf(f, first ? "" : ","); first = false; };
    for (const auto &var : resources.uniform_buffers) {
        begin();
        std::fprintf(f, "{\"kind\":\"cbv\",\"name\":\"%s\",\"metal_slot\":%u}",
                     compiler.get_name(var.id).c_str(),
                     compiler.get_automatic_msl_resource_binding(var.id));
    }
    for (const auto &var : resources.separate_images) {
        const auto &type = compiler.get_type(var.base_type_id);
        std::string name = compiler.get_name(var.id);
        begin();
        std::fprintf(f, "{\"kind\":\"%s\",\"name\":\"%s\",\"metal_slot\":%u,"
                        "\"dim\":\"%s\",\"arrayed\":%s,\"ms\":%s,\"depth\":%s,\"sampled\":\"%s\"}",
                     type.image.dim == spv::DimBuffer ? "buffer" : "texture", name.c_str(),
                     compiler.get_automatic_msl_resource_binding(var.id),
                     dim_name(type.image.dim),
                     type.image.arrayed ? "true" : "false", type.image.ms ? "true" : "false",
                     depth_msl_type(msl, name) ? "true" : "false", sampled_name(compiler, type));
    }
    for (const auto &var : resources.storage_buffers) {
        const auto &type = compiler.get_type(var.base_type_id);
        begin();
        std::fprintf(f, "{\"kind\":\"ssbo\",\"name\":\"%s\",\"metal_slot\":%u,"
                        "\"arrayed\":%s,\"sampled\":\"%s\"}",
                     compiler.get_name(var.id).c_str(),
                     compiler.get_automatic_msl_resource_binding(var.id),
                     (!type.array.empty()) ? "true" : "false",
                     sampled_name(compiler, type));
    }
    for (const auto &var : resources.separate_samplers) {
        begin();
        std::fprintf(f, "{\"kind\":\"sampler\",\"name\":\"%s\",\"metal_slot\":%u}",
                     compiler.get_name(var.id).c_str(),
                     compiler.get_automatic_msl_resource_binding(var.id));
    }
    for (const auto &var : resources.storage_images) {
        const auto &type = compiler.get_type(var.base_type_id);
        begin();
        std::fprintf(f, "{\"kind\":\"uav\",\"name\":\"%s\",\"metal_slot\":%u,"
                        "\"dim\":\"%s\",\"arrayed\":%s,\"sampled\":\"%s\"",
                     compiler.get_name(var.id).c_str(),
                     compiler.get_automatic_msl_resource_binding(var.id),
                     dim_name(type.image.dim), type.image.arrayed ? "true" : "false",
                     sampled_name(compiler, type));
        // Atomics on a texture buffer go through a device buffer that must
        // alias the texture's memory (SPIRV-Cross "<name>_atomic"); the host
        // binds the backing MTLBuffer there.  Without it the atomics land in
        // whatever the slot holds.
        uint32_t atomic_slot = compiler.get_automatic_msl_resource_binding_secondary(var.id);
        if (atomic_slot != uint32_t(-1))
            std::fprintf(f, ",\"atomic_slot\":%u", atomic_slot);
        std::fprintf(f, "}");
    }
    std::fprintf(f, "]");
    // Metal takes the threadgroup size from the host at dispatch time.
    if (compiler.get_execution_model() == spv::ExecutionModelGLCompute)
        std::fprintf(f, ",\"workgroup\":[%u,%u,%u]",
                     compiler.get_execution_mode_argument(spv::ExecutionModeLocalSize, 0),
                     compiler.get_execution_mode_argument(spv::ExecutionModeLocalSize, 1),
                     compiler.get_execution_mode_argument(spv::ExecutionModeLocalSize, 2));
    std::fprintf(f, "}\n");
    std::fclose(f);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <in.spv> <out.metal> [out.json] [--msl-version N]\n", argv[0]);
        return 2;
    }
    const char *json_path = nullptr;
    uint32_t msl_version = 20100;
    for (int i = 3; i < argc; i++) {
        if (!std::strcmp(argv[i], "--msl-version") && i + 1 < argc)
            msl_version = (uint32_t)std::strtoul(argv[++i], nullptr, 0);
        else if (argv[i][0] != '-')
            json_path = argv[i];
    }

    FILE *f = std::fopen(argv[1], "rb");
    if (!f) { std::perror(argv[1]); return 1; }
    std::fseek(f, 0, SEEK_END);
    long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint32_t> spirv((size_t)size / 4);
    if (std::fread(spirv.data(), 1, (size_t)size, f) != (size_t)size) {
        std::fclose(f); std::fprintf(stderr, "short read: %s\n", argv[1]); return 1;
    }
    std::fclose(f);

    try {
        CompilerMSL compiler(spirv);
        auto opts = compiler.get_msl_options();
        opts.msl_version = msl_version;
        opts.texture_buffer_native = true;
        compiler.set_msl_options(opts);

        if (compiler.get_execution_model() == spv::ExecutionModelFragment) {
            auto resources = compiler.get_shader_resources();
            for (const auto &var : resources.stage_inputs) {
                if (compiler.has_decoration(var.id, spv::DecorationBuiltIn))
                    continue;
                const auto &type = compiler.get_type(var.base_type_id);
                if (composite_type(type))
                    continue;
                if (!compiler.has_decoration(var.id, spv::DecorationLocation))
                    continue;
                MSLShaderInterfaceVariable input = {};
                input.location = compiler.get_decoration(var.id, spv::DecorationLocation);
                input.component = compiler.has_decoration(var.id, spv::DecorationComponent)
                    ? compiler.get_decoration(var.id, spv::DecorationComponent) : 0;
                input.format = MSL_SHADER_VARIABLE_FORMAT_OTHER;
                input.builtin = BuiltInMax;
                input.vecsize = 4;
                input.rate = MSL_SHADER_VARIABLE_RATE_PER_VERTEX;
                compiler.add_msl_shader_input(input);
            }
        }

        std::string msl = compiler.compile();
        if (compiler.get_execution_model() == spv::ExecutionModelVertex)
            widen_vertex_outputs(msl);
        if (json_path)
            write_reflection(compiler, msl, json_path);
        FILE *out = std::fopen(argv[2], "wb");
        if (!out) { std::perror(argv[2]); return 1; }
        std::fwrite(msl.data(), 1, msl.size(), out);
        std::fclose(out);
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "spirv-cross: %s\n", e.what());
        return 1;
    }
}
