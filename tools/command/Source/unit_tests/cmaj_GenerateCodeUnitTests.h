//
//     ,ad888ba,                              88
//    d8"'    "8b
//   d8            88,dba,,adba,   ,aPP8A.A8  88     The Cmajor Toolkit
//   Y8,           88    88    88  88     88  88
//    Y8a.   .a8P  88    88    88  88,   ,88  88     (C)2024 Cmajor Software Ltd
//     '"Y888Y"'   88    88    88  '"8bbP"Y8  88     https://cmajor.dev
//                                           ,88
//                                        888P"
//
//  The Cmajor project is subject to commercial or open-source licensing.
//  You may use it under the terms of the GPLv3 (see www.gnu.org/licenses), or
//  visit https://cmajor.dev to learn about our commercial licence options.
//
//  CMAJOR IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL WARRANTIES, WHETHER
//  EXPRESSED OR IMPLIED, INCLUDING MERCHANTABILITY AND FITNESS FOR PURPOSE, ARE
//  DISCLAIMED.

#pragma once

#include <filesystem>
#include "cmajor/API/cmaj_Engine.h"
#include "choc/text/choc_Files.h"
#include "choc/containers/choc_ArgumentList.h"

// Defined in cmaj_command_Generate.h: what `cmaj generate` runs for a patch.
void generateFromPatch (choc::ArgumentList&, std::filesystem::path patchManifestFile, std::string targetType,
                        std::string outputFile, const cmaj::BuildSettings&, const choc::value::Value& engineOptions);

/// Tests of Engine::generateCode() and of `cmaj generate` for the Javascript
/// target: which WebAssembly modules a build holds, and what the build log says
/// about where the time went.
namespace cmaj::generate_code_tests
{
   #if CMAJ_ENABLE_CODEGEN_LLVM_WASM

    static std::string source()
    {
        return R"(
            processor Halve [[ main ]]
            {
                input stream float in;
                output stream float out;

                void main()
                {
                    loop
                    {
                        out <- in * 0.5f;
                        advance();
                    }
                }
            }
        )";
    }

    struct Generated
    {
        cmaj::Engine::CodeGenOutput output;
        std::string buildLog;
    };

    static Generated generate (const std::string& target, const std::string& options)
    {
        Generated result;
        cmaj::DiagnosticMessageList messages;
        cmaj::Program program;

        if (! program.parse (messages, "", source()))
        {
            result.output.messages = messages;
            return result;
        }

        auto engine = cmaj::Engine::create();
        engine.setBuildSettings (cmaj::BuildSettings().setFrequency (44100.0).setMaxBlockSize (64).setSessionID (1));

        if (! engine.load (messages, program, [] (const cmaj::ExternalVariable&) -> choc::value::Value { return {}; }, {}))
        {
            result.output.messages = messages;
            return result;
        }

        for (const auto& endpoint : engine.getInputEndpoints())
            (void) engine.getEndpointHandle (endpoint.endpointID);

        for (const auto& endpoint : engine.getOutputEndpoints())
            (void) engine.getEndpointHandle (endpoint.endpointID);

        result.output = engine.generateCode (target, options);
        result.buildLog = engine.getLastBuildLog();
        return result;
    }

    /// The generated class holds each WebAssembly module as a function that
    /// returns its bytes.
    static size_t countWebAssemblyModules (std::string_view javascript)
    {
        constexpr std::string_view startOfModuleBytes = "return new Uint8Array([";
        size_t count = 0;

        for (auto i = javascript.find (startOfModuleBytes); i != std::string_view::npos;
                  i = javascript.find (startOfModuleBytes, i + startOfModuleBytes.length()))
            ++count;

        return count;
    }

    static bool contains (std::string_view text, std::string_view part)
    {
        return text.find (part) != std::string_view::npos;
    }

    //==============================================================================
    inline void runUnitTests (choc::test::TestProgress& progress)
    {
        CHOC_CATEGORY (GenerateCode);

        {
            CHOC_TEST (AJavascriptBuildHoldsASIMDModuleAndOneWithout)

            auto built = generate ("javascript", {});

            CHOC_EXPECT_FALSE (built.output.messages.hasErrors());
            CHOC_EXPECT_EQ (countWebAssemblyModules (built.output.generatedCode), 2u);
            CHOC_EXPECT_TRUE (contains (built.output.generatedCode, "_getWasmBytesSIMD"));
            CHOC_EXPECT_TRUE (contains (built.output.generatedCode, "_getWasmBytesNonSIMD"));
        }

        {
            CHOC_TEST (TheSIMDOptionChoosesWhichModulesAreBuilt)

            auto simdOnly = generate ("javascript", R"({ "SIMD": "simd-only" })");
            auto noSIMD   = generate ("javascript", R"({ "SIMD": "disable" })");

            CHOC_EXPECT_FALSE (simdOnly.output.messages.hasErrors());
            CHOC_EXPECT_FALSE (noSIMD.output.messages.hasErrors());
            CHOC_EXPECT_EQ (countWebAssemblyModules (simdOnly.output.generatedCode), 1u);
            CHOC_EXPECT_EQ (countWebAssemblyModules (noSIMD.output.generatedCode), 1u);

            // One module is half the work, and the two modules are not the same
            CHOC_EXPECT_TRUE (simdOnly.output.generatedCode != noSIMD.output.generatedCode);
            CHOC_EXPECT_FALSE (contains (simdOnly.output.generatedCode, "isSIMDAvailable"));
        }

        {
            CHOC_TEST (TheBuildLogOfAGenerateNamesItsPhases)

            // A host that waits half a minute for a large program needs to be able
            // to say where the time went, as it can for a link.
            auto built = generate ("javascript", R"({ "SIMD": "simd-only" })");

            CHOC_EXPECT_FALSE (built.output.messages.hasErrors());
            CHOC_EXPECT_TRUE (contains (built.buildLog, "Total build time:"));
            CHOC_EXPECT_TRUE (contains (built.buildLog, "load: "));
            CHOC_EXPECT_TRUE (contains (built.buildLog, "compile: "));
            CHOC_EXPECT_TRUE (contains (built.buildLog, "generate: "));
        }

        {
            CHOC_TEST (CmajGenerateForJavascriptPassesTheSIMDOptionOn)

            // `cmaj generate --target=javascript --simd-only` built both modules:
            // the option reached the webaudio targets and not this one.
            auto folder = std::filesystem::temp_directory_path() / "cmaj_generate_code_tests";
            std::filesystem::remove_all (folder);
            std::filesystem::create_directories (folder);

            choc::file::replaceFileWithContent ((folder / "Halve.cmajor").string(), source());
            choc::file::replaceFileWithContent ((folder / "Halve.cmajorpatch").string(),
                                                R"({ "CmajorVersion": 1, "ID": "dev.cmajor.tests.halve", "version": "1.0", "name": "Halve", "source": "Halve.cmajor" })");

            auto build = [&] (const std::string& outputName, std::string_view simdMode)
            {
                choc::ArgumentList args;
                auto options = choc::value::createObject ("options");
                options.addMember ("worker", "quickjs");

                if (! simdMode.empty())
                    options.addMember ("SIMD", simdMode);

                auto outputFile = (folder / outputName).string();

                generateFromPatch (args, folder / "Halve.cmajorpatch", "javascript", outputFile,
                                   cmaj::BuildSettings().setFrequency (44100.0).setMaxBlockSize (64), options);

                return choc::file::loadFileAsString (outputFile);
            };

            CHOC_EXPECT_EQ (countWebAssemblyModules (build ("both.js", {})), 2u);
            CHOC_EXPECT_EQ (countWebAssemblyModules (build ("simd.js", "simd-only")), 1u);

            std::filesystem::remove_all (folder);
        }
    }

   #else

    inline void runUnitTests (choc::test::TestProgress&) {}

   #endif
}
