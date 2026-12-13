/* SPDX-License-Identifier: Apache-2.0 */
#include "guard.h"
#include "Luau/Compiler.h"
#include "Luau/Frontend.h"
#include "Luau/BuiltinDefinitions.h"
#include "Luau/FileResolver.h"
#include <cstdlib>
#include <cstring>

extern "C" WAKA_API int waka_host_compile(const char* source, size_t size,
    unsigned char** bytes, size_t* length, WakaDiagnostic* d)
{
    if (bytes) *bytes = nullptr;
    if (length) *length = 0;
    return waka::guard(d, [&] {
        if (!source || !bytes || !length) return waka::diagnostic(d, 1, "Invalid arguments");
        std::string code = Luau::compile(std::string(source, size));
        if (code.empty() || code[0] == 0)
            return waka::diagnostic(d, 2, code.empty() ? "Empty compiler output" : code.c_str()+1);
        void* allocation = std::malloc(code.size());
        if (!allocation) return waka::diagnostic(d, 3, "Out of host memory");
        std::memcpy(allocation, code.data(), code.size());
        *bytes = static_cast<unsigned char*>(allocation); *length = code.size();
        return waka::diagnostic(d, 0, "");
    });
}
extern "C" WAKA_API int waka_host_analyze(const char* source, size_t size, WakaDiagnostic* d)
{
    return waka::guard(d, [&] {
        if (!source) return waka::diagnostic(d, 1, "Invalid source");
        struct Files : Luau::NullFileResolver {
            std::string source;
            std::optional<Luau::SourceCode> readSource(const Luau::ModuleName&) override
            { return Luau::SourceCode{source, Luau::SourceCode::Module}; }
        } files;
        files.source.assign(source, size);
        Luau::NullConfigResolver config;
        config.defaultConfig.mode = Luau::Mode::Strict;
        Luau::Frontend frontend(Luau::SolverMode::New, &files, &config);
        Luau::registerBuiltinGlobals(frontend, frontend.globals);
        Luau::freeze(frontend.globals.globalTypes);
        const auto result = frontend.check("W0");
        return waka::diagnostic(d, result.errors.empty() ? 0 : 2,
            result.errors.empty() ? "" : "Luau analysis reported errors (W0 feasibility API)");
    });
}
extern "C" WAKA_API void waka_host_free(void* p) { std::free(p); }
