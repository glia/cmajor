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

#include "../../../modules/compiler/include/cmaj_ErrorHandling.h"
#include "choc/platform/choc_UnitTest.h"
#include "choc/containers/choc_ArgumentList.h"

#include "../../../modules/server/include/cmaj_PatchPlayerServer.h"
#include "../../../include/cmajor/COM/cmaj_Library.h"
#include "unit_tests/cmaj_APIUnitTests.h"
#include "unit_tests/cmaj_PatchHelperUnitTests.h"
#include "unit_tests/cmaj_BuildCacheUnitTests.h"
#include "unit_tests/cmaj_GraphvizUnitTests.h"
#include "unit_tests/cmaj_CLAPPluginUnitTests.h"
#include "unit_tests/cmaj_LocalFileCacheUnitTests.h"
#include "unit_tests/cmaj_PerformerStateUnitTests.h"
#include "unit_tests/cmaj_TangentUnitTests.h"
#include "unit_tests/cmaj_FrontEndScalingUnitTests.h"
#include "unit_tests/cmaj_GenerateCodeUnitTests.h"

//==============================================================================
static void runAllTests (choc::test::TestProgress& progress, bool tangentsOnly)
{
    /// Add your tests here!

    if (tangentsOnly)
    {
        cmaj::tangent_tests::runUnitTests (progress);
        return;
    }

    cmaj::api_tests::runUnitTests (progress);
    cmaj::patch_helper_tests::runUnitTests (progress);
    cmaj::build_cache_tests::runUnitTests (progress);
    cmaj::graphviz_tests::runUnitTests (progress);
    cmaj::plugin::clap::test::runUnitTests (progress);
    cmaj::local_file_cache_tests::runUnitTests (progress);
    cmaj::performer_state_tests::runUnitTests (progress);
    cmaj::tangent_tests::runUnitTests (progress);
    cmaj::front_end_scaling_tests::runUnitTests (progress);
    cmaj::generate_code_tests::runUnitTests (progress);
    cmaj::runServerUnitTests (progress);
}


//==============================================================================
void runUnitTests (choc::ArgumentList& args, const choc::value::Value&, cmaj::BuildSettings&)
{
    int iterations = 1;

    if (auto it = args.removeIntValue<int> ("--iterations"))
        iterations = *it;

    // --tangents runs only the Tangents category (the Enzyme derivative tests)
    const bool tangentsOnly = args.removeIfFound ("--tangents");

    while (iterations > 0)
    {
        choc::test::TestProgress progress;
        runAllTests (progress, tangentsOnly);
        progress.printReport();

        if (progress.numFails > 0)
            throw std::runtime_error ("");

        --iterations;
    }
}
