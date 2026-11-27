// Compiles ReShade FX effects with ReShade's own compiler (reshadefx, BSD-3) to Vulkan SPIR-V and prints what a
// runtime has to provide: textures (semantics, sizes, formats, render target / storage use), samplers, storages,
// uniforms with their special sources, techniques and passes. Each entry point is assembled on its own to prove the
// SPIR-V is complete. Usage: fx_probe <effect.fx> <include dir> <width> <height> [NAME=VALUE ...]
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"
#include "effect_codegen.hpp"
#include <cstdio>
#include <memory>
#include <string>

int main(int argc, char** argv)
{
    if (argc < 5) { std::fprintf(stderr, "usage: fx_probe effect.fx include width height [NAME=VALUE...]\n"); return 2; }
    reshadefx::preprocessor pp;
    pp.add_macro_definition("__RESHADE__", "60400");
    pp.add_macro_definition("__RESHADE_PERMUTATION__", "0");
    pp.add_macro_definition("__RESHADE_PERFORMANCE_MODE__", "1");
    pp.add_macro_definition("__VENDOR__", "4098");
    pp.add_macro_definition("__DEVICE__", "0");
    pp.add_macro_definition("__RENDERER__", "131072"); // Vulkan
    pp.add_macro_definition("__APPLICATION__", "0");
    pp.add_macro_definition("BUFFER_WIDTH", argv[3]);
    pp.add_macro_definition("BUFFER_HEIGHT", argv[4]);
    pp.add_macro_definition("BUFFER_RCP_WIDTH", "(1.0 / BUFFER_WIDTH)");
    pp.add_macro_definition("BUFFER_RCP_HEIGHT", "(1.0 / BUFFER_HEIGHT)");
    pp.add_macro_definition("BUFFER_COLOR_SPACE", "1");
    pp.add_macro_definition("BUFFER_COLOR_FORMAT", "28"); // r8g8b8a8_unorm
    pp.add_macro_definition("BUFFER_COLOR_BIT_DEPTH", "8");
    for (int i = 5; i < argc; ++i) {
        std::string d = argv[i];
        const auto eq = d.find('=');
        pp.add_macro_definition(d.substr(0, eq), eq == std::string::npos ? "1" : d.substr(eq + 1));
    }
    pp.add_include_path(argv[2]);
    pp.append_string(
        "#define tex2Doffset(s, coords, offset) tex2D(s, coords, offset)\n"
        "#define tex2Dlodoffset(s, coords, offset) tex2Dlod(s, coords, offset)\n"
        "#define tex2Dgather(s, t, c) tex2Dgather##c(s, t)\n"
        "#define tex2Dgatheroffset(s, t, o, c) tex2Dgather##c(s, t, o)\n"
        "#define tex2Dgather0 tex2DgatherR\n#define tex2Dgather1 tex2DgatherG\n"
        "#define tex2Dgather2 tex2DgatherB\n#define tex2Dgather3 tex2DgatherA\n");
    const bool preprocessed = pp.append_file(argv[1]);
    std::printf("preprocess %s\n%s", preprocessed ? "ok" : "FAILED", pp.errors().c_str());
    if (!preprocessed) return 1;
    std::unique_ptr<reshadefx::codegen> cg(reshadefx::create_codegen_spirv(true, false, true, false, false));
    reshadefx::parser parser;
    const bool parsed = parser.parse(pp.output(), cg.get());
    std::printf("parse %s\n%s", parsed ? "ok" : "FAILED", parser.errors().c_str());
    if (!parsed) return 1;
    const auto& m = cg->module();
    for (const auto& t : m.textures) {
        std::printf("texture %s sem=%s %ux%ux%u levels=%u type=%d fmt=%d rt=%d storage=%d\n", t.unique_name.c_str(),
            t.semantic.c_str(), t.width, t.height, unsigned(t.depth), unsigned(t.levels), int(t.type), int(t.format),
            t.render_target, t.storage_access);
        for (const auto& a : t.annotations)
            if (a.name == "source") std::printf("  source=%s\n", a.value.string_data.c_str());
    }
    for (const auto& s : m.samplers)
        std::printf("sampler %s tex=%s filter=%d addr=%d,%d,%d srgb=%d\n", s.unique_name.c_str(), s.texture_name.c_str(),
            int(s.filter), int(s.address_u), int(s.address_v), int(s.address_w), s.srgb);
    for (const auto& s : m.storages)
        std::printf("storage %s tex=%s level=%u\n", s.unique_name.c_str(), s.texture_name.c_str(), unsigned(s.level));
    for (const auto& u : m.uniforms) {
        std::string source;
        for (const auto& a : u.annotations) if (a.name == "source") source = a.value.string_data;
        std::printf("uniform %s size=%u offset=%u%s%s\n", u.name.c_str(), u.size, u.offset, source.empty() ? "" : " source=",
            source.c_str());
    }
    std::printf("spec_constants %zu, uniform bytes %u\n", m.spec_constants.size(), m.total_uniform_size);
    for (const auto& t : m.techniques) {
        std::printf("technique %s passes=%zu\n", t.name.c_str(), t.passes.size());
        for (const auto& p : t.passes) {
            std::printf("  pass %s %s%s%s%s%s rt0=%s viewport=%ux%ux%u verts=%u mips=%d clear=%d blend0=%d stencil=%d\n",
                p.name.c_str(), p.cs_entry_point.empty() ? "" : "cs=", p.cs_entry_point.c_str(),
                p.ps_entry_point.empty() ? "" : "ps=", p.ps_entry_point.c_str(), p.vs_entry_point.empty() ? "" : " vs",
                p.render_target_names[0].c_str(), p.viewport_width, p.viewport_height, p.viewport_dispatch_z,
                p.num_vertices, p.generate_mipmaps, p.clear_render_targets, p.blend_enable[0], p.stencil_enable);
        }
    }
    unsigned ok = 0, bad = 0;
    size_t bytes = 0;
    for (const auto& e : m.entry_points) {
        std::string binary, assembly, errors;
        if (cg->assemble_code_for_entry_point(e.first, binary, assembly, errors)) { ++ok; bytes += binary.size(); }
        else { ++bad; std::printf("entry %s FAILED %s\n", e.first.c_str(), errors.c_str()); }
    }
    std::printf("entry points %u assembled (%zu bytes SPIR-V), %u failed\n", ok, bytes, bad);
    return bad ? 1 : 0;
}
