//
//     ,ad888ba,                                88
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

#include <cstring>
#include <map>

#include "cmajor/helpers/cmaj_Patch.h"
#include "cmaj_PatchHelperUnitTests.h"

namespace cmaj::build_cache_tests
{

/// A cache that keeps its entries in memory, so a test can see what a build
/// stored and hand it back to the next build.
struct MemoryCache final  : public choc::com::ObjectWithAtomicRefCount<CacheDatabaseInterface, MemoryCache>
{
    void store (const char* key, const void* data, uint64_t size) override
    {
        entries[key] = std::string (static_cast<const char*> (data), static_cast<size_t> (size));
    }

    uint64_t reload (const char* key, void* dest, uint64_t destSize) override
    {
        auto e = entries.find (key);

        if (e == entries.end())
            return 0;

        if (dest != nullptr && destSize >= e->second.size())
            std::memcpy (dest, e->second.data(), e->second.size());

        return e->second.size();
    }

    std::map<std::string, std::string> entries;
};

/// The layout of a cache entry written by the LLVM engine (see
/// LLVMEngine::LinkedCode): a magic, a format version, the string dictionary,
/// then the object files, one per codegen part.
struct ObjectCacheEntry
{
    std::string magic;
    uint32_t version = 0, dictionarySize = 0, numParts = 0;

    static ObjectCacheEntry parse (const std::string& data)
    {
        ObjectCacheEntry e;

        if (data.size() < 16)
            return e;

        e.magic = data.substr (0, 4);
        e.version = choc::memory::readLittleEndian<uint32_t> (data.data() + 4);
        e.dictionarySize = choc::memory::readLittleEndian<uint32_t> (data.data() + 8);

        if (data.size() >= 16 + e.dictionarySize)
            e.numParts = choc::memory::readLittleEndian<uint32_t> (data.data() + 12 + e.dictionarySize);

        return e;
    }
};

/// Writes a constant level to its output, so a block is unambiguous, and has a
/// few event inputs so the program contains several exported functions (one
/// `sendEvent` per input) for the codegen split to distribute.
static std::string createConstantSource (float level)
{
    return choc::text::replace (R"(
        processor Test [[ main ]]
        {
            input event float32 e1, e2, e3;
            output stream float32 out;

            float32 offset;

            event e1 (float32 v) { offset += v; }
            event e2 (float32 v) { offset -= v; }
            event e3 (float32 v) { offset = v; }

            void main() { loop { out <- LEVELf + offset; advance(); } }
        }
    )", "LEVEL", choc::text::floatToString (level));
}

static bool loadConstant (Patch& patch, float level)
{
    return patch_helper_tests::loadTestPatch (patch, patch_helper_tests::createBasicManifest(),
                                              createConstantSource (level), 4, 4, 0, 1);
}

/// Renders one block and returns its first sample.
static float renderFirstSample (Patch& patch)
{
    std::array<float, 4> buffer {};
    std::array<float*, 1> buffers { { buffer.data() } };
    buffer.fill (-1.0f);
    patch.process (buffers.data(), 4, [] (auto&&...) {});
    return buffer[0];
}

static void runBuildCacheTests (choc::test::TestProgress& progress)
{
    CHOC_CATEGORY (BuildCache);

    {
        CHOC_TEST (BuildLogNamesTheLinkPhases)

        // A host that wants to tell its user why a load took as long as it
        // did needs the link broken down: IR generation, optimisation, native
        // codegen and the JIT link are the phases that scale with the program.
        Patch patch;
        patch_helper_tests::initTestPatch (patch);

        if (! loadConstant (patch, 1.0f))
        {
            CHOC_FAIL ("Failed to load patch");
            return;
        }

        const auto log = patch.getLastBuildLog();

        for (auto phase : { "link/ir", "link/optimise", "link/codegen", "link/jit" })
            if (log.find (phase) == std::string::npos)
                CHOC_FAIL ("Build log lacks phase " + std::string (phase) + ": " + log);
    }

    {
        CHOC_TEST (ACachedProgramIsRestoredFromObjectCodeWithoutCodegen)

        // The expensive phases are IR generation, optimisation and codegen.
        // A program that has been built once on this machine must come back
        // from the cache as native object code: no IR, no optimiser, no
        // codegen - just the link.
        auto cache = choc::com::create<MemoryCache>();

        {
            Patch first;
            patch_helper_tests::initTestPatch (first);
            first.cache = CacheDatabaseInterface::Ptr (cache);

            if (! loadConstant (first, 0.25f))
            {
                CHOC_FAIL ("Failed to load patch");
                return;
            }

            CHOC_EXPECT_EQ (cache->entries.size(), (size_t) 1);
            CHOC_EXPECT_TRUE (first.getLastBuildLog().find ("link/codegen") != std::string::npos);
            CHOC_EXPECT_TRUE (first.getLastBuildLog().find ("cache: miss") != std::string::npos);
            CHOC_EXPECT_TRUE (first.getLastBuildLog().find ("cache: stored") != std::string::npos);
            CHOC_EXPECT_NEAR (renderFirstSample (first), 0.25f, 0.0001f);
        }

        Patch second;
        patch_helper_tests::initTestPatch (second);
        second.cache = CacheDatabaseInterface::Ptr (cache);

        if (! loadConstant (second, 0.25f))
        {
            CHOC_FAIL ("Failed to reload patch from the cache");
            return;
        }

        const auto log = second.getLastBuildLog();
        CHOC_EXPECT_TRUE (log.find ("link/cache") != std::string::npos);
        CHOC_EXPECT_TRUE (log.find ("cache: hit") != std::string::npos);
        CHOC_EXPECT_TRUE (log.find ("link/ir") == std::string::npos);
        CHOC_EXPECT_TRUE (log.find ("link/optimise") == std::string::npos);
        CHOC_EXPECT_TRUE (log.find ("link/codegen") == std::string::npos);
        CHOC_EXPECT_NEAR (renderFirstSample (second), 0.25f, 0.0001f);
    }

    {
        CHOC_TEST (ACacheEntryHoldsOneObjectFilePerCodegenPart)

        // Native codegen runs in parallel: the optimised module is split into
        // parts and each part is compiled on its own thread. The entry keeps
        // the parts separate so a cached load links exactly what was built.
        auto cache = choc::com::create<MemoryCache>();
        Patch patch;
        patch_helper_tests::initTestPatch (patch);
        patch.createEngine = []
        {
            auto options = choc::value::createObject ("options", "codegenThreads", 3);
            return Engine::create ({}, std::addressof (options));
        };
        patch.cache = CacheDatabaseInterface::Ptr (cache);

        if (! loadConstant (patch, 0.5f))
        {
            CHOC_FAIL ("Failed to load patch");
            return;
        }

        CHOC_EXPECT_EQ (cache->entries.size(), (size_t) 1);

        if (! cache->entries.empty())
        {
            const auto entry = ObjectCacheEntry::parse (cache->entries.begin()->second);
            CHOC_EXPECT_EQ (entry.magic, std::string ("CMJO"));
            CHOC_EXPECT_EQ (entry.numParts, (uint32_t) 3);
        }

        CHOC_EXPECT_NEAR (renderFirstSample (patch), 0.5f, 0.0001f);

        // ..and the parts link back together on a cache hit
        Patch again;
        patch_helper_tests::initTestPatch (again);
        again.createEngine = patch.createEngine;
        again.cache = CacheDatabaseInterface::Ptr (cache);
        CHOC_EXPECT_TRUE (loadConstant (again, 0.5f));
        CHOC_EXPECT_TRUE (again.getLastBuildLog().find ("link/cache") != std::string::npos);
        CHOC_EXPECT_NEAR (renderFirstSample (again), 0.5f, 0.0001f);
    }

    {
        CHOC_TEST (JITCacheKeyNamesTheHostCPU)

        // An object file is built for the CPU it was compiled on, so a cache
        // shared between machines (or moved between them) must never serve
        // one CPU's code to another: the key names the CPU, not just the
        // architecture.
        auto cache = choc::com::create<MemoryCache>();
        Patch patch;
        patch_helper_tests::initTestPatch (patch);
        patch.cache = CacheDatabaseInterface::Ptr (cache);

        if (! loadConstant (patch, 1.0f))
        {
            CHOC_FAIL ("Failed to load patch");
            return;
        }

        CHOC_EXPECT_EQ (cache->entries.size(), (size_t) 1);

        if (! cache->entries.empty())
        {
            // <main>_<arch>-<vendor>-<os>-<cpu>_<hash>: the target sits between
            // the last two underscores (the main processor's name may itself
            // contain underscores; the target never does).
            const auto& key = cache->entries.begin()->first;
            const auto lastUnderscore = key.rfind ('_');
            const auto targetStart = lastUnderscore == std::string::npos || lastUnderscore == 0
                                        ? std::string::npos : key.rfind ('_', lastUnderscore - 1);
            CHOC_EXPECT_TRUE (targetStart != std::string::npos);

            if (targetStart != std::string::npos)
            {
                const auto target = key.substr (targetStart + 1, lastUnderscore - targetStart - 1);
                const auto fields = choc::text::splitString (target, '-', false);
                CHOC_EXPECT_EQ (fields.size(), (size_t) 4);
                CHOC_EXPECT_TRUE (fields.size() == 4 && ! fields[3].empty() && fields[3] != "unknown");
            }
        }
    }
}

//==============================================================================
inline bool runUnitTests (choc::test::TestProgress& progress)
{
    runBuildCacheTests (progress);
    return progress.numFails == 0;
}

} // namespace cmaj::build_cache_tests
