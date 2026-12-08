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

#include <chrono>
#include <sstream>
#include "cmajor/API/cmaj_Engine.h"

/// Tests that the front-end's cost grows with the size of a program and not
/// with the number of paths through its graphs, or with the square of its
/// length. Each has a time budget hundreds of times what the work needs, so
/// they fail only when an algorithm goes back to doing the work per path, or
/// per lookup.
namespace cmaj::front_end_scaling_tests
{
    using Clock = std::chrono::steady_clock;

    static double secondsSince (Clock::time_point start)
    {
        return std::chrono::duration<double> (Clock::now() - start).count();
    }

    /// A graph of `stages` pairs of nodes in which each node is fed by both nodes
    /// of the pair before it: 2 * stages nodes and 2^stages paths from the input
    /// to the output. One node of each pair has a latency of 1 frame and the
    /// other 2, so the graph's latency is 2 * stages.
    static std::string createLadderGraph (int stages, std::string_view nodeType = "Pass")
    {
        std::ostringstream s;

        s << "processor Pass (int delay)\n"
             "{\n"
             "    input stream float in;\n"
             "    output stream float out;\n"
             "    processor.latency = delay;\n"
             "    void main() { loop { out <- in; advance(); } }\n"
             "}\n\n"
             "graph Pair (int delay)\n"
             "{\n"
             "    input stream float in;\n"
             "    output stream float out;\n"
             "    node first = Pass (delay), second = Pass (1);\n"
             "    connection in -> first -> second -> out;\n"
             "}\n\n"
             "graph Ladder [[ main ]]\n"
             "{\n"
             "    input stream float in;\n"
             "    output stream float out;\n\n";

        for (int i = 0; i < stages; ++i)
            s << "    node a" << i << " = " << nodeType << " (1), b" << i << " = " << nodeType << " (2);\n";

        s << "\n    connection\n    {\n"
             "        in -> a0.in, b0.in;\n";

        for (int i = 1; i < stages; ++i)
            for (auto dest : { 'a', 'b' })
                s << "        a" << (i - 1) << ".out, b" << (i - 1) << ".out -> " << dest << i << ".in;\n";

        s << "        a" << (stages - 1) << ".out, b" << (stages - 1) << ".out -> out;\n"
             "    }\n"
             "}\n";

        return s.str();
    }

    /// A graph in which every one of `numNodes` nodes feeds every other through a
    /// one-frame delay, as the cells of a network do: no path without a delay
    /// leads back to its start, and the number of routes that visit each node at
    /// most once grows with the factorial of `numNodes`. No node has a latency
    /// unless `latencyOfFirstNode` gives the first one some.
    static std::string createFeedbackNetwork (int numNodes, int latencyOfFirstNode = 0)
    {
        std::ostringstream s;

        s << "processor Cell (int delay)\n"
             "{\n"
             "    input stream float in;\n"
             "    output stream float out;\n"
             "    processor.latency = delay;\n"
             "    void main() { loop { out <- in * 0.01f; advance(); } }\n"
             "}\n\n"
             "graph Network [[ main ]]\n"
             "{\n"
             "    input stream float in;\n"
             "    output stream float out;\n\n";

        for (int i = 0; i < numNodes; ++i)
            s << "    node n" << i << " = Cell (" << (i == 0 ? latencyOfFirstNode : 0) << ");\n";

        s << "\n    connection\n    {\n";

        for (int i = 0; i < numNodes; ++i)
        {
            s << "        in -> n" << i << ".in;\n"
              << "        n" << i << ".out -> out;\n";

            for (int j = 0; j < numNodes; ++j)
                if (i != j)
                    s << "        n" << i << ".out -> [1] -> n" << j << ".in;\n";
        }

        s << "    }\n"
             "}\n";

        return s.str();
    }

    struct BuiltProgram
    {
        bool ok = false;
        double latency = 0, seconds = 0;
        std::string messages;
    };

    static BuiltProgram build (const std::string& source)
    {
        BuiltProgram result;
        auto start = Clock::now();

        cmaj::DiagnosticMessageList messages;
        cmaj::Program program;

        if (program.parse (messages, "", source))
        {
            auto engine = cmaj::Engine::create();
            engine.setBuildSettings (cmaj::BuildSettings().setFrequency (44100.0).setMaxBlockSize (64));

            if (engine.load (messages, program, [] (const cmaj::ExternalVariable&) -> choc::value::Value { return {}; }, {})
                 && engine.link (messages, {}))
            {
                if (auto performer = engine.createPerformer())
                {
                    result.ok = true;
                    result.latency = performer.getLatency();
                }
            }
        }

        result.seconds = secondsSince (start);
        result.messages = messages.toString();
        return result;
    }

    //==============================================================================
    static void latencyOfASmallLadder (choc::test::TestProgress& progress)
    {
        CHOC_TEST (LatencyIsTheLongestPathThroughAGraph);

        auto built = build (createLadderGraph (4));
        CHOC_EXPECT_TRUE (built.ok);
        CHOC_EXPECT_EQ (built.messages, std::string());
        CHOC_EXPECT_EQ (built.latency, 8.0);
    }

    static void latencyThroughNestedGraphs (choc::test::TestProgress& progress)
    {
        CHOC_TEST (LatencyOfANodeThatIsAGraphIsThatGraphsLatency);

        // Each Pair (n) is a graph of latency n + 1, so the pairs have 2 and 3 frames
        auto built = build (createLadderGraph (3, "Pair"));
        CHOC_EXPECT_TRUE (built.ok);
        CHOC_EXPECT_EQ (built.messages, std::string());
        CHOC_EXPECT_EQ (built.latency, 9.0);
    }

    /// 2^28 paths. A front-end that walks every path (once to look for feedback
    /// loops, once to measure the latency) needs half a minute for this; one
    /// that visits each node once needs a few milliseconds.
    static void buildTimeDoesNotGrowWithTheNumberOfPaths (choc::test::TestProgress& progress)
    {
        CHOC_TEST (BuildTimeDoesNotGrowWithTheNumberOfPathsThroughAGraph);

        constexpr int stages = 28;
        constexpr double budgetSeconds = 5.0;

        auto built = build (createLadderGraph (stages));
        CHOC_EXPECT_TRUE (built.ok);
        CHOC_EXPECT_EQ (built.latency, 2.0 * stages);

        if (built.seconds > budgetSeconds)
            CHOC_FAIL ("A graph of " + std::to_string (2 * stages) + " nodes took "
                         + std::to_string (built.seconds) + " seconds to build");
    }

    /// 11 nodes that all feed each other: millions of routes to walk if the latency
    /// is measured along every one that passes no node twice (half a minute's work;
    /// one node more makes it ten minutes), though no node here has any latency to
    /// add up.
    static void buildTimeDoesNotGrowWithTheRoutesThroughFeedbackLoops (choc::test::TestProgress& progress)
    {
        CHOC_TEST (BuildTimeDoesNotGrowWithTheRoutesThroughFeedbackLoops);

        constexpr int numNodes = 11;
        constexpr double budgetSeconds = 5.0;

        auto built = build (createFeedbackNetwork (numNodes));
        CHOC_EXPECT_TRUE (built.ok);
        CHOC_EXPECT_EQ (built.messages, std::string());
        CHOC_EXPECT_EQ (built.latency, 0.0);

        if (built.seconds > budgetSeconds)
            CHOC_FAIL ("A network of " + std::to_string (numNodes) + " nodes took "
                         + std::to_string (built.seconds) + " seconds to build");
    }

    static void latencyInsideAFeedbackLoop (choc::test::TestProgress& progress)
    {
        CHOC_TEST (LatencyOfANodeInsideAFeedbackLoopIsCountedOnce);

        // The longest route that visits no node twice passes the node with the latency once
        auto built = build (createFeedbackNetwork (4, 7));
        CHOC_EXPECT_TRUE (built.ok);
        CHOC_EXPECT_EQ (built.messages, std::string());
        CHOC_EXPECT_EQ (built.latency, 7.0);
    }

    static void feedbackIsStillFound (choc::test::TestProgress& progress)
    {
        CHOC_TEST (FeedbackInALadderIsStillReported);

        // The same ladder with its last node fed back into its first
        auto source = createLadderGraph (6);
        auto insertAt = source.rfind ("    }\n}");
        CHOC_EXPECT_TRUE (insertAt != std::string::npos);
        source.insert (insertAt, "        b5.out -> a0.in;\n");

        auto built = build (source);
        CHOC_EXPECT_FALSE (built.ok);

        const std::string expected = "Feedback cycle in graph: a0 -> a1 -> a2 -> a3 -> a4 -> b5 -> a0";

        if (! choc::text::contains (built.messages, expected))
            CHOC_FAIL ("Expected \"" + expected + "\" in: " + built.messages);
    }

    //==============================================================================
    /// `lines` lines, each "line <n> " followed by padding and a multi-byte character
    static std::string createLongSource (size_t lines)
    {
        std::string s;
        s.reserve (lines * 104);

        for (size_t i = 0; i < lines; ++i)
        {
            auto line = "line " + std::to_string (i + 1) + " ";
            line.append (96 - line.length(), 'x');
            s += line + "\xc3\xa9\n";   // é: two bytes, one column
        }

        return s;
    }

    static void lineAndColumnAreTheSameAsCountingFromTheStart (choc::test::TestProgress& progress)
    {
        CHOC_TEST (LineAndColumnOfALocationMatchACountFromTheStartOfTheFile);

        cmaj::SourceFileList list;
        auto& file = list.add ("test.cmajor", createLongSource (200) + "last line, no newline", false);
        auto start = file.getUTF8();
        auto length = file.content.length();

        // Every byte offset that starts a character, including the end of the file
        for (size_t offset = 0; offset <= length; ++offset)
        {
            if ((static_cast<unsigned char> (file.content.c_str()[offset]) & 0xc0) == 0x80)
                continue;

            cmaj::CodeLocation location { choc::text::UTF8Pointer (file.content.data() + offset) };
            auto expected = choc::text::findLineAndColumn (start, location.text);
            auto found = list.getLineAndColumn (location);

            if (found.line != expected.line || found.column != expected.column)
                CHOC_FAIL ("At offset " + std::to_string (offset) + ": expected " + expected.toString() + ", found " + found.toString());
        }

        auto afterMultiByteChar = list.getLineAndColumn ({ choc::text::UTF8Pointer (file.content.data() + 98) });
        CHOC_EXPECT_EQ (afterMultiByteChar.line, 1u);
        CHOC_EXPECT_EQ (afterMultiByteChar.column, 98u);

        cmaj::SourceFileList emptyList;
        auto& empty = emptyList.add ("empty.cmajor", {}, false);
        auto atStart = emptyList.getLineAndColumn (empty.getCodeLocation());
        CHOC_EXPECT_EQ (atStart.line, 1u);
        CHOC_EXPECT_EQ (atStart.column, 1u);
    }

    /// 40,000 lookups in a 2 MB file: 40 GB of text to read if each one counts
    /// from the start of the file, a few milliseconds with an index of the lines.
    static void lineAndColumnLookupsDoNotRescanTheFile (choc::test::TestProgress& progress)
    {
        CHOC_TEST (LineAndColumnLookupsDoNotReadTheFileFromTheStartEachTime);

        constexpr size_t lines = 20000, lookups = 40000;
        constexpr double budgetSeconds = 3.0;

        cmaj::SourceFileList list;
        auto& file = list.add ("long.cmajor", createLongSource (lines), false);
        auto bytesPerLine = file.content.length() / lines;
        CHOC_EXPECT_EQ (bytesPerLine, 99u);

        auto start = Clock::now();
        size_t wrong = 0;

        for (size_t i = 0; i < lookups; ++i)
        {
            auto line = (i * 7919u) % lines;    // spread over the whole file
            auto column = i % 90u;
            auto found = list.getLineAndColumn ({ choc::text::UTF8Pointer (file.content.data() + line * bytesPerLine + column) });

            if (found.line != line + 1 || found.column != column + 1)
                ++wrong;
        }

        auto seconds = secondsSince (start);
        CHOC_EXPECT_EQ (wrong, 0u);

        if (seconds > budgetSeconds)
            CHOC_FAIL (std::to_string (lookups) + " lookups in a file of " + std::to_string (lines)
                         + " lines took " + std::to_string (seconds) + " seconds");
    }

    //==============================================================================
    void runUnitTests (choc::test::TestProgress& progress)
    {
        CHOC_CATEGORY (FrontEndScaling);

        latencyOfASmallLadder (progress);
        latencyThroughNestedGraphs (progress);
        latencyInsideAFeedbackLoop (progress);
        feedbackIsStillFound (progress);
        lineAndColumnAreTheSameAsCountingFromTheStart (progress);
        lineAndColumnLookupsDoNotRescanTheFile (progress);
        buildTimeDoesNotGrowWithTheNumberOfPaths (progress);
        buildTimeDoesNotGrowWithTheRoutesThroughFeedbackLoops (progress);
    }
}
