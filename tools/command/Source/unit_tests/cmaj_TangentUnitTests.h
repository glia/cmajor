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

#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include "../../../../include/cmajor/API/cmaj_Engine.h"
#include "choc/platform/choc_UnitTest.h"

namespace cmaj::tangent_tests
{

/// Tangent (forward-mode derivative) lanes: a program linked with
/// BuildSettings::setTangentWidth (N) carries, next to its own state and
/// outputs, N copies holding d(state)/d(seed) and d(output)/d(seed), where the
/// seed is whatever the host added to a lane with seedTangent(). The tests
/// check the derivatives against hand-derived values and against central
/// finite differences of the plain program.

/// out = in * gain: d(out)/d(gain) is the input itself.
static constexpr const char* gainSource = R"(
    processor Gain [[ main ]]
    {
        input stream float32 in;
        output stream float32 out;
        input value float32 gain [[ name: "Gain", min: 0, max: 2, init: 1 ]];

        void main()
        {
            loop
            {
                out <- in * gain;
                advance();
            }
        }
    }
)";

/// A 25-wide vector written and read with a computed index each frame (the
/// shape of the Groove Mixer's learned matrix): out = in * gain through the
/// vector, so d(out)/d(gain) is the input.
static constexpr const char* dynamicIndexSource = R"(
    processor DynVec [[ main ]]
    {
        input stream float32 in;
        output stream float32 out;
        input value float32 gain [[ name: "Gain", min: 0, max: 2, init: 1 ]];

        float<25> table;
        int cursor;

        void main()
        {
            loop
            {
                table[wrap<25> (cursor)] = in * gain;
                out <- table.at (cursor);
                cursor = (cursor + 1) % 25;
                advance();
            }
        }
    }
)";

/// Two adjacent channels picked out of a vector stream with a run-time index,
/// shaped like Glia's AudioInput node (`audioIn.at (offset)` and
/// `audioIn.at (offset + 1)` on a float<12>). Two reads make LLVM load the
/// vector into a register and `extractelement` from it with a non-constant
/// index; a single read, or summing the two, becomes a scalar load instead
/// and never reaches that path.
static constexpr const char* registerVectorPairSource = R"(
    graph RegisterVectorPair [[ main ]]
    {
        input stream float<4> in;
        output stream float out;
        output stream float outNext;
        input value float gain [[ name: "Gain", min: 0, max: 2, init: 1 ]];
        input value int pair;

        node pick = PickPair;
        node amp = Amp;

        connection
        {
            in -> pick.in;
            pair -> pick.pair;
            pick.first -> amp.in;
            gain -> amp.gain;
            amp.out -> out;
            pick.second -> outNext;
        }
    }

    processor PickPair
    {
        input stream float<4> in;
        output stream float first;
        output stream float second;
        input value int pair;

        void main()
        {
            loop
            {
                let offset = wrap<4> (pair * 2);
                first <- in.at (offset);
                second <- in.at (offset + 1);
                advance();
            }
        }
    }

    processor Amp
    {
        input stream float in;
        output stream float out;
        input value float gain;

        void main() { loop { out <- in * gain; advance(); } }
    }
)";

/// A one-pole smoother with a float64 coefficient: the derivative of the
/// output with respect to the coefficient depends on the whole history, so it
/// proves the tangent of the state is carried across frames and blocks.
static constexpr const char* smootherSource = R"(
    processor Smoother [[ main ]]
    {
        input stream float32 in;
        output stream float32 out;
        input value float64 coeff [[ name: "Coeff", min: 0, max: 1, init: 0.1 ]];

        float64 y;

        void main()
        {
            loop
            {
                y += coeff * (float64 (in) - y);
                out <- float32 (y);
                advance();
            }
        }
    }
)";

/// A 64-frame delay line behind a gain, built the way the Glia Delay builds
/// its buffer (a state array indexed by a wrap<> position): the tangent of
/// `gain` has to travel through the buffer and come out 64 frames late.
static constexpr const char* delaySource = R"(
    processor DelayedGain [[ main ]]
    {
        input stream float32 in;
        output stream float32 out;
        input value float32 gain [[ name: "Gain", min: 0, max: 2, init: 1 ]];

        float32[64] buffer;
        wrap<64> pos;

        void main()
        {
            loop
            {
                out <- buffer[pos];
                buffer[pos] = in * gain;
                ++pos;
                advance();
            }
        }
    }
)";

/// The gain inside a graph, fed from a graph-level value input the way Glia's
/// renderer hoists every parameter: the seed goes to the graph-level slot and
/// must reach the node through the graph's per-frame copy.
static constexpr const char* graphGainSource = R"(
    processor Gain
    {
        input stream float32 in;
        output stream float32 out;
        input value float32 gain;

        void main()
        {
            loop
            {
                out <- in * gain;
                advance();
            }
        }
    }

    graph Main [[ main ]]
    {
        input stream float32 in;
        output stream float32 out;
        input value float32 gain [[ name: "Gain", min: 0, max: 2, init: 1 ]];

        node g = Gain;

        connection
        {
            in -> g.in;
            gain -> g.gain;
            g.out -> out;
        }
    }
)";

/// The plug-in host test's cell: a graph-level learnable `bias` copied into
/// the node each frame, a membrane output that sounds when the bias is high,
/// the bias on the audio output. Used to replay the shadow trainer's exact
/// flow: snapshot a plain build, restore into a lane build, differentiate.
static constexpr const char* cellSource = R"(
    processor Cell
    {
        input stream float<12> in;
        output stream float<12> out;
        output stream float64 vmOut;
        input value float bias [[ name: "Bias", min: 0, max: 1, init: 0 ]];

        float64 phase;

        void main()
        {
            loop
            {
                phase += 10.0 / processor.frequency;
                if (phase >= 1.0) phase -= 1.0;
                let pulse = phase < 0.5 ? 1.0 : 0.0;
                vmOut <- 60.0 * float64 (bias) * pulse;
                out <- float<12> (bias);
                advance();
            }
        }
    }

    graph MainGraph [[ main ]]
    {
        input stream float<12> stream_input_0;
        output stream float<12> stream_output_0;
        input event std::midi::Message midiIn;
        output stream float64 cell_vmOut;
        input value float cell_bias [[ name: "Bias", min: 0, max: 1, init: 0 ]];

        node cell = Cell;

        connection
        {
            stream_input_0 -> cell.in;
            cell_bias -> cell.bias;
            cell.out -> stream_output_0;
            cell.vmOut -> cell_vmOut;
        }
    }
)";

struct LinkedProgram
{
    cmaj::Engine engine;
    cmaj::EndpointHandle inHandle = {}, outHandle = {}, paramHandle = {};
    cmaj::DiagnosticMessageList messages;
    bool ok = false;

    LinkedProgram (const char* source, const char* paramName, uint32_t maxBlockSize, uint32_t tangentWidth)
    {
        engine = cmaj::Engine::create();
        cmaj::Program program;

        if (! program.parse (messages, "Test.cmajor", source))
            return;

        engine.setBuildSettings (cmaj::BuildSettings().setFrequency (44100.0)
                                                      .setMaxBlockSize (maxBlockSize)
                                                      .setTangentWidth (tangentWidth));

        if (! engine.load (messages, program, {}, {}))
            return;

        inHandle    = engine.getEndpointHandle ("in");
        outHandle   = engine.getEndpointHandle ("out");
        paramHandle = engine.getEndpointHandle (paramName);

        if (! engine.link (messages, {}))
            return;

        ok = inHandle != 0 && outHandle != 0 && paramHandle != 0;
    }
};

/// Renders `numFrames` of a constant input through a freshly created performer
/// and returns the output frames.
template <typename ParamType>
static std::vector<float> renderPlain (LinkedProgram& p, ParamType paramValue, float inputValue, uint32_t numFrames, uint32_t blockSize)
{
    auto performer = p.engine.createPerformer();
    std::vector<float> output;
    std::vector<float> input (blockSize, inputValue);
    std::vector<float> block (blockSize);

    for (uint32_t done = 0; done < numFrames; done += blockSize)
    {
        performer.setBlockSize (blockSize);
        performer.setInputValue (p.paramHandle, paramValue, 0);
        performer.setInputFrames (p.inHandle, input.data(), blockSize);
        performer.advance();
        performer.copyOutputFrames (p.outHandle, block.data(), blockSize);
        output.insert (output.end(), block.begin(), block.end());
    }

    return output;
}


//==============================================================================
/// An opt-in benchmark and finite-difference check on a real single-file
/// processor, driven by the environment so it can be pointed at the Glia
/// nodes without copying them into the test:
///
///   CMAJ_TANGENT_BENCH_SOURCE=/path/to/Neuron.cmajor      a single-file [[ main ]] processor or graph
///   CMAJ_TANGENT_BENCH_WIDTH=8                             tangent lanes to link; a list (1,2,4,8) runs
///                                                           the whole check once per width
///   CMAJ_TANGENT_BENCH_PARAMS=bias,tau,chill               value inputs to seed, one per lane
///   CMAJ_TANGENT_BENCH_SET=tau=0.5,bias=0.3                values to set (every value input first
///                                                           gets its `init` annotation, as a host would)
///   CMAJ_TANGENT_BENCH_OUTPUT=vmOut                        the output stream to differentiate
///   CMAJ_TANGENT_BENCH_SECONDS=1                           length of the measured window at 48 kHz
///   CMAJ_TANGENT_BENCH_WARMUP=0.5                          seed after a warm-up: a plain performer runs this
///                                                           long, its state is snapshotted and restored into
///                                                           the tangent build, the lanes are cleared and
///                                                           seeded, and the finite difference restarts from
///                                                           the same snapshot (what a shadow trainer does;
///                                                           every cached coefficient is warm). Default: 0,
///                                                           a fresh performer.
///   CMAJ_TANGENT_BENCH_DELTA=1e-3                          finite-difference step (in the input's units)
///   CMAJ_TANGENT_BENCH_TOLERANCE=1                         fail when a lane is further than this many per
///                                                           cent of the largest finite difference from it
///                                                           (default: report only)
///   CMAJ_TANGENT_BENCH_INPUT_HZ=110                        feed a 0.5-amplitude sine at this frequency into the
///                                                           first audio input stream (default: silence)
///   CMAJ_TANGENT_BENCH_BLOCK=512                           frames per block
///   CMAJ_TANGENT_BENCH_OPT=4                               optimisation level (4 = fast maths, the plug-in's)
///
/// For example, the Glia Neuron's cached coefficients, seeded the trainer's way:
///
///   CMAJ_TANGENT_BENCH_SOURCE=~/Glia/patches/Neuron/Neuron.cmajor CMAJ_TANGENT_BENCH_WIDTH=8 \
///   CMAJ_TANGENT_BENCH_PARAMS=bias,tau,chill,temperature,ahpDecayRate CMAJ_TANGENT_BENCH_SET=bias=0.3 \
///   CMAJ_TANGENT_BENCH_WARMUP=0.25 CMAJ_TANGENT_BENCH_SECONDS=0.05 cmaj unit-test --tangents
///
/// It prints CPU milliseconds per second of audio for advance() and for
/// advanceWithTangents() (CPU time, so the figures survive a loaded machine),
/// and for each seeded parameter compares the lane's tangent of the output
/// over the last block with a central finite difference of the plain program.
/// Value inputs are set in their own type (float32, float64 or int32) and the
/// finite difference divides by the step actually taken after a float32 input
/// has rounded it. A non-finite tangent (or reference) fails the test: a NaN
/// lane is never reported as zero.
struct BenchProgram
{
    cmaj::Engine engine;
    cmaj::DiagnosticMessageList messages;
    enum class ValueKind { float32, float64, int32, other };
    struct ValueInput { std::string name; cmaj::EndpointHandle handle = {}; ValueKind kind = ValueKind::other; };
    std::vector<ValueInput> valueInputs;
    std::vector<std::pair<cmaj::EndpointHandle, double>> initValues;
    cmaj::EndpointHandle outHandle = {};
    cmaj::EndpointHandle inHandle = {};
    uint32_t inChannels = 0;
    bool inIsFloat32 = true;
    bool ok = false;

    BenchProgram (const std::string& source, const std::string& outputName, uint32_t blockSize, uint32_t width, int optimisationLevel = 4)
    {
        engine = cmaj::Engine::create();
        cmaj::Program program;

        if (! program.parse (messages, "Bench.cmajor", source))
            return;

        engine.setBuildSettings (cmaj::BuildSettings().setFrequency (48000.0)
                                                      .setMaxBlockSize (blockSize)
                                                      .setOptimisationLevel (optimisationLevel)
                                                      .setTangentWidth (width));

        if (! engine.load (messages, program, {}, {}))
            return;

        for (auto& e : engine.getInputEndpoints())
        {
            if (e.isStream() && e.getNumAudioChannels() > 0 && inHandle == 0)
            {
                auto id = e.endpointID.toString();
                inHandle = engine.getEndpointHandle (id.c_str());
                inChannels = e.getNumAudioChannels();
                inIsFloat32 = e.dataTypes.front().isFloat32();
                continue;
            }

            if (! e.isValue())
                continue;

            auto id = e.endpointID.toString();
            auto handle = engine.getEndpointHandle (id.c_str());
            auto& type = e.dataTypes.front();
            valueInputs.push_back ({ id, handle, type.isFloat32() ? ValueKind::float32
                                                 : type.isFloat64() ? ValueKind::float64
                                                 : type.isInt32() ? ValueKind::int32 : ValueKind::other });

            if (e.annotation.isObject() && e.annotation.hasObjectMember ("init"))
                initValues.push_back ({ handle, e.annotation["init"].getWithDefault (0.0) });
        }

        outHandle = engine.getEndpointHandle (outputName.c_str());

        if (! engine.link (messages, {}))
            return;

        ok = outHandle != 0;
    }

    cmaj::EndpointHandle findValueInput (const std::string& name) const
    {
        for (auto& v : valueInputs)
            if (v.name == name)
                return v.handle;

        return {};
    }

    ValueKind getKind (cmaj::EndpointHandle handle) const
    {
        for (auto& v : valueInputs)
            if (v.handle == handle)
                return v.kind;

        return ValueKind::other;
    }

    /// The value the program will actually hold when asked for `value`.
    double roundToInputType (cmaj::EndpointHandle handle, double value) const
    {
        switch (getKind (handle))
        {
            case ValueKind::float32:  return double (static_cast<float> (value));
            case ValueKind::int32:    return double (static_cast<int32_t> (value));
            case ValueKind::float64:
            case ValueKind::other:
            default:                  return value;
        }
    }

    /// Sets a value input in its own type (handing a float32 to a float64
    /// endpoint would make the program read eight bytes from four).
    void setValue (cmaj::Performer& p, cmaj::EndpointHandle handle, double value) const
    {
        switch (getKind (handle))
        {
            case ValueKind::float32:  p.setInputValue (handle, static_cast<float> (value), 0); break;
            case ValueKind::float64:  p.setInputValue (handle, value, 0); break;
            case ValueKind::int32:    p.setInputValue (handle, static_cast<int32_t> (value), 0); break;
            case ValueKind::other:
            default:                  break;
        }
    }

    /// Feeds the first audio input stream with a sine (all channels), or nothing.
    void feedInput (cmaj::Performer& p, double hz, uint64_t startFrame, uint32_t numFrames, double sampleRate)
    {
        if (inHandle == 0 || hz <= 0)
            return;

        if (inIsFloat32)
        {
            std::vector<float> frames ((size_t) numFrames * inChannels);

            for (uint32_t f = 0; f < numFrames; ++f)
                for (uint32_t c = 0; c < inChannels; ++c)
                    frames[f * inChannels + c] = 0.5f * (float) std::sin (2.0 * 3.141592653589793 * hz * double (startFrame + f) / sampleRate);

            p.setInputFrames (inHandle, frames.data(), numFrames);
        }
        else
        {
            std::vector<double> frames ((size_t) numFrames * inChannels);

            for (uint32_t f = 0; f < numFrames; ++f)
                for (uint32_t c = 0; c < inChannels; ++c)
                    frames[f * inChannels + c] = 0.5 * std::sin (2.0 * 3.141592653589793 * hz * double (startFrame + f) / sampleRate);

            p.setInputFrames (inHandle, frames.data(), numFrames);
        }
    }

    cmaj::Performer createPerformer (const std::vector<std::pair<std::string, double>>& settings)
    {
        auto p = engine.createPerformer();
        p.setBlockSize (1);

        for (auto& init : initValues)
            setValue (p, init.first, init.second);

        for (auto& s : settings)
            if (auto h = findValueInput (s.first))
                setValue (p, h, s.second);

        return p;
    }
};

static std::vector<std::string> splitList (const std::string& text)
{
    std::vector<std::string> result;
    std::stringstream ss (text);
    std::string item;

    while (std::getline (ss, item, ','))
        if (! item.empty())
            result.push_back (item);

    return result;
}

inline void runBenchmarkIfRequested (choc::test::TestProgress& progress)
{
    auto* sourcePath = std::getenv ("CMAJ_TANGENT_BENCH_SOURCE");

    if (sourcePath == nullptr)
        return;

    auto getEnv = [] (const char* name, const char* fallback) -> std::string
    {
        auto* v = std::getenv (name);
        return v != nullptr ? std::string (v) : std::string (fallback);
    };

    std::ifstream file (sourcePath);
    std::stringstream buffer;
    buffer << file.rdbuf();
    auto source = buffer.str();

    const auto seconds = std::atof (getEnv ("CMAJ_TANGENT_BENCH_SECONDS", "1").c_str());
    const auto warmUpSeconds = std::atof (getEnv ("CMAJ_TANGENT_BENCH_WARMUP", "0").c_str());
    const auto outputName = getEnv ("CMAJ_TANGENT_BENCH_OUTPUT", "vmOut");
    const auto params = splitList (getEnv ("CMAJ_TANGENT_BENCH_PARAMS", "bias"));
    const auto inputHz = std::atof (getEnv ("CMAJ_TANGENT_BENCH_INPUT_HZ", "0").c_str());
    const auto tolerancePercent = std::atof (getEnv ("CMAJ_TANGENT_BENCH_TOLERANCE", "-1").c_str());
    std::vector<std::pair<std::string, double>> settings;

    for (auto& item : splitList (getEnv ("CMAJ_TANGENT_BENCH_SET", "")))
        if (auto eq = item.find ('='); eq != std::string::npos)
            settings.push_back ({ item.substr (0, eq), std::stod (item.substr (eq + 1)) });

    const auto blockSize = static_cast<uint32_t> (std::max (1, std::atoi (getEnv ("CMAJ_TANGENT_BENCH_BLOCK", "512").c_str())));
    const auto optimisationLevel = std::atoi (getEnv ("CMAJ_TANGENT_BENCH_OPT", "4").c_str());
    const uint32_t sampleRate = 48000;
    const auto numBlocks = std::max (1u, static_cast<uint32_t> (seconds * sampleRate / blockSize));
    const auto numWarmUpBlocks = warmUpSeconds > 0 ? std::max (1u, static_cast<uint32_t> (warmUpSeconds * sampleRate / blockSize)) : 0u;
    const double delta = std::atof (getEnv ("CMAJ_TANGENT_BENCH_DELTA", "1e-3").c_str());

    std::unique_ptr<BenchProgram> plainProgram;

    for (auto& widthText : splitList (getEnv ("CMAJ_TANGENT_BENCH_WIDTH", "4")))
    {
        const auto width = static_cast<uint32_t> (std::atoi (widthText.c_str()));
        choc::test::ScopedTest test (progress, "RealProcessorBenchmark_Width" + std::to_string (width));

        if (plainProgram == nullptr)
            plainProgram = std::make_unique<BenchProgram> (source, outputName, blockSize, 0, optimisationLevel);

        auto linkStart = std::chrono::steady_clock::now();
        auto linkCPUStart = std::clock();
        BenchProgram tangentProgram (source, outputName, blockSize, width, optimisationLevel);
        auto linkSeconds = std::chrono::duration<double> (std::chrono::steady_clock::now() - linkStart).count();
        auto linkCPUSeconds = double (std::clock() - linkCPUStart) / CLOCKS_PER_SEC;

        if (! tangentProgram.ok || ! plainProgram->ok)
        {
            CHOC_FAIL ("Failed to build the benchmark program: " + tangentProgram.messages.toString() + plainProgram->messages.toString());
            continue;
        }

        std::cout << "Tangent benchmark: " << sourcePath << ", width " << width << ", -O" << optimisationLevel
                  << ", " << numBlocks << " x " << blockSize << " frames, link " << linkSeconds << " s (" << linkCPUSeconds << " CPU s)" << std::endl;

        // Runs `blocks` blocks from frame `firstBlock * blockSize` of the input
        // signal, leaving the last block's output frames in `lastBlock` if given.
        auto runBlocks = [&] (cmaj::Performer& p, BenchProgram& program, uint32_t firstBlock, uint32_t blocks, bool withTangents, std::vector<double>* lastBlock)
        {
            for (uint32_t b = 0; b < blocks; ++b)
            {
                p.setBlockSize (blockSize);
                program.feedInput (p, inputHz, (uint64_t) (firstBlock + b) * blockSize, blockSize, sampleRate);

                if (withTangents)
                    p.advanceWithTangents();
                else
                    p.advance();

                if (lastBlock != nullptr)
                    p.copyOutputFrames (program.outHandle, lastBlock->data(), blockSize);
            }
        };

        auto timeRun = [&] (cmaj::Performer& p, BenchProgram& program, uint32_t firstBlock, bool withTangents) -> double
        {
            auto start = std::clock();
            runBlocks (p, program, firstBlock, numBlocks, withTangents, nullptr);
            return 1000.0 * double (std::clock() - start) / CLOCKS_PER_SEC / seconds;
        };

        // The state the measured window starts from: a fresh performer, or
        // with CMAJ_TANGENT_BENCH_WARMUP the snapshot of a plain performer that
        // has run for that long (every cache in the program warm), restored into
        // the tangent build the way a shadow trainer does it.
        std::vector<uint8_t> snapshot;

        if (numWarmUpBlocks > 0)
        {
            auto live = plainProgram->createPerformer (settings);
            runBlocks (live, *plainProgram, 0, numWarmUpBlocks, false, nullptr);
            snapshot = live.getState();

            if (snapshot.empty() || snapshot.size() != tangentProgram.engine.createPerformer().getStateSize())
            {
                CHOC_FAIL ("The plain build's state snapshot does not fit the tangent build");
                continue;
            }
        }

        auto startPlain = [&] (const std::vector<std::pair<std::string, double>>& s)
        {
            auto p = plainProgram->createPerformer (s);

            if (! snapshot.empty())
            {
                p.restoreState (snapshot);

                // the knobs again, on top of the restored state: only a changed one moves
                for (auto& entry : s)
                    if (auto h = plainProgram->findValueInput (entry.first))
                        plainProgram->setValue (p, h, entry.second);
            }

            return p;
        };

        auto plain = startPlain (settings);
        auto plainMsPerSecond = timeRun (plain, *plainProgram, numWarmUpBlocks, false);

        auto tangent = tangentProgram.createPerformer (settings);

        if (! snapshot.empty())
            tangent.restoreState (snapshot);

        tangent.clearTangents();

        for (size_t i = 0; i < params.size() && i < width; ++i)
        {
            auto h = tangentProgram.findValueInput (params[i]);

            if (h == 0 || tangent.seedTangent (static_cast<uint32_t> (i), h, 1.0) != cmaj::Result::Ok)
                CHOC_FAIL ("Cannot seed " + params[i] + ": not a float value input of this program");
        }

        auto tangentMsPerSecond = timeRun (tangent, tangentProgram, numWarmUpBlocks, true);

        if (numWarmUpBlocks > 0)
            std::cout << "  seeded after a " << warmUpSeconds << " s warm-up and a state round-trip (plain build -> tangent build)" << std::endl;

        std::cout << "  advance():             " << plainMsPerSecond << " CPU ms per second of audio" << std::endl;
        std::cout << "  advanceWithTangents(): " << tangentMsPerSecond << " CPU ms per second of audio ("
                  << tangentMsPerSecond / plainMsPerSecond << "x)" << std::endl;

        // Finite-difference check over the last block of the run: the lane's
        // tangent of the output against (y(p + h) - y(p - h)) / 2h from two plain
        // runs that start from the same state.
        std::vector<double> tangentOut (blockSize), above (blockSize), below (blockSize);

        for (size_t i = 0; i < params.size() && i < width; ++i)
        {
            const auto handle = plainProgram->findValueInput (params[i]);

            if (handle == 0)
                continue;

            tangent.copyTangentOutputFrames (static_cast<uint32_t> (i), tangentProgram.outHandle, tangentOut.data(), blockSize);
            double base = 0;

            for (auto& init : plainProgram->initValues)
                if (init.first == handle)
                    base = init.second;

            for (auto& entry : settings)
                if (entry.first == params[i])
                    base = entry.second;

            auto runPlain = [&] (double value, std::vector<double>& dest)
            {
                auto s = settings;
                s.push_back ({ params[i], value });   // the last setting of a name wins
                auto p = startPlain (s);
                runBlocks (p, *plainProgram, numWarmUpBlocks, numBlocks, false, std::addressof (dest));
            };

            // the step actually taken, after the input's own type has rounded it
            const auto upper = plainProgram->roundToInputType (handle, base + delta);
            const auto lower = plainProgram->roundToInputType (handle, base - delta);

            if (! (upper > lower))
            {
                CHOC_FAIL ("The finite-difference step vanishes in the type of " + params[i]);
                continue;
            }

            runPlain (upper, above);
            runPlain (lower, below);

            double maxError = 0, maxFD = 0, maxTangent = 0;
            uint32_t nonFinite = 0, nonFiniteReference = 0;

            for (uint32_t f = 0; f < blockSize; ++f)
            {
                auto fd = (above[f] - below[f]) / (upper - lower);

                if (! std::isfinite (tangentOut[f]))
                    ++nonFinite;

                if (! std::isfinite (fd))
                    ++nonFiniteReference;
                else
                    maxFD = std::max (maxFD, std::abs (fd));

                if (! std::isfinite (tangentOut[f]) || ! std::isfinite (fd))
                    continue;

                maxError = std::max (maxError, std::abs (tangentOut[f] - fd));
                maxTangent = std::max (maxTangent, std::abs (tangentOut[f]));
            }

            const auto percent = maxFD > 0 ? 100.0 * maxError / maxFD : (maxError > 0 ? 100.0 : 0.0);

            std::cout << "  d(" << outputName << ")/d(" << params[i] << ") at " << base << ": max |tangent| " << maxTangent
                      << ", max |finite difference| " << maxFD
                      << ", max |difference| " << maxError
                      << " (" << percent << "% of the finite difference)";

            if (nonFinite > 0)
                std::cout << ", " << nonFinite << " NON-FINITE tangent frames of " << blockSize;

            if (nonFiniteReference > 0)
                std::cout << ", " << nonFiniteReference << " NON-FINITE finite-difference frames of " << blockSize;

            std::cout << std::endl;

            // A NaN or an infinity in a lane is a failure, never a zero.
            if (nonFinite > 0)
                CHOC_FAIL ("Non-finite tangent of " + outputName + " with respect to " + params[i]);

            if (nonFiniteReference > 0)
                CHOC_FAIL ("The plain program itself is non-finite around " + params[i] + " = " + std::to_string (base));

            if (tolerancePercent >= 0 && ! (percent <= tolerancePercent))
                CHOC_FAIL ("d(" + outputName + ")/d(" + params[i] + ") is " + std::to_string (percent)
                             + "% away from the finite difference (allowed: " + std::to_string (tolerancePercent) + "%)");
        }
    }
}

//==============================================================================
/// Finite-difference checks, one tiny processor per intrinsic or code shape
/// that the Glia Groove and Harmony engines use (exp, sqrt, pow, sin, cos, tan,
/// tanh, log, log10, min/max/clamp/abs/select, ceil/floor/roundToInt, lerp,
/// remainder, vector dot/sum, a bool or integer state member next to an active
/// float, a coefficient cached behind a "has the knob moved?" test).
///
/// Every case has the same endpoints:
///
///     input stream float64 in;  output stream float64 out;
///     input value <float32|float64> p;      the knob that is differentiated
///     input value float64 q;                a second knob, held at 1
///
/// and is run with one lane seeded on `p` and one left unseeded, at the default
/// optimisation level and at -O4 (fast maths, what the Glia plug-in builds
/// with). The lane's tangent of `out` is compared, frame by frame, with a
/// central finite difference of the plain build computed in float64; for a
/// float32 knob the step actually taken (after rounding to float32) is the
/// divisor.
struct FiniteDifferenceCase
{
    const char* name;
    bool paramIsFloat64;
    double value;          // where the knob sits
    double step;           // finite-difference step
    double tolerance;      // relative to the largest finite difference in the run
    const char* members;   // state declarations
    const char* body;      // one frame: `x` is the input sample, must write `out`
    bool expectZero = false;   // the derivative is exactly zero (a step function away from its steps)
    bool plainBuildAborts = false;   // LLVM asserts on a build without lanes: take the reference from a one-lane build's advance()
};

static std::string makeFiniteDifferenceSource (const FiniteDifferenceCase& c)
{
    return std::string ("processor P [[ main ]]\n{\n"
                        "    input stream float64 in;\n    output stream float64 out;\n")
            + "    input value " + (c.paramIsFloat64 ? "float64" : "float32") + " p;\n"
            + "    input value float64 q;\n"
            + c.members + "\n"
            + "    void main() { loop { let x = in; " + c.body + " advance(); } }\n}\n";
}

struct FiniteDifferenceProgram
{
    cmaj::Engine engine;
    cmaj::EndpointHandle in = {}, out = {}, p = {}, q = {};
    cmaj::DiagnosticMessageList messages;
    bool paramIsFloat64 = true;
    bool ok = false;

    static constexpr uint32_t blockSize = 32, numBlocks = 3, numFrames = blockSize * numBlocks;

    FiniteDifferenceProgram (const FiniteDifferenceCase& c, uint32_t tangentWidth, int optimisationLevel)
        : paramIsFloat64 (c.paramIsFloat64)
    {
        engine = cmaj::Engine::create();
        cmaj::Program program;

        if (! program.parse (messages, "Test.cmajor", makeFiniteDifferenceSource (c)))
            return;

        engine.setBuildSettings (cmaj::BuildSettings().setFrequency (48000.0)
                                                      .setMaxBlockSize (blockSize)
                                                      .setOptimisationLevel (optimisationLevel)
                                                      .setTangentWidth (tangentWidth));

        if (! engine.load (messages, program, {}, {}))
            return;

        in  = engine.getEndpointHandle ("in");
        out = engine.getEndpointHandle ("out");
        p   = engine.getEndpointHandle ("p");
        q   = engine.getEndpointHandle ("q");

        if (! engine.link (messages, {}))
            return;

        ok = in != 0 && out != 0 && p != 0 && q != 0;
    }

    /// The input signal: positive, never constant, away from 0.5 and 0.6 for
    /// only some frames so that threshold tests take both branches.
    static double inputFrame (uint32_t frame)     { return 0.6 + 0.3 * std::sin (0.21 * double (frame)); }

    /// Runs the whole test signal. With `tangents` non-null the program is
    /// advanced with its lanes (lane 0 seeded on p) and both lanes are returned.
    /// The knobs are sent once, before the first block and before the seed,
    /// the way a host sets a parameter and then asks for its sensitivity.
    std::vector<double> run (double paramValue, std::vector<double>* tangents, std::vector<double>* unseeded,
                             uint32_t seededLane = 0, uint32_t unseededLane = 1)
    {
        auto performer = engine.createPerformer();
        std::vector<double> output, input (blockSize), block (blockSize);

        performer.setBlockSize (blockSize);

        if (paramIsFloat64)
            performer.setInputValue (p, paramValue, 0);
        else
            performer.setInputValue (p, static_cast<float> (paramValue), 0);

        performer.setInputValue (q, 1.0, 0);

        if (tangents != nullptr)
        {
            performer.clearTangents();
            performer.seedTangent (seededLane, p, 1.0);
        }

        for (uint32_t b = 0; b < numBlocks; ++b)
        {
            for (uint32_t i = 0; i < blockSize; ++i)
                input[i] = inputFrame (b * blockSize + i);

            performer.setBlockSize (blockSize);
            performer.setInputFrames (in, input.data(), blockSize);

            if (tangents != nullptr)
                performer.advanceWithTangents();
            else
                performer.advance();

            performer.copyOutputFrames (out, block.data(), blockSize);
            output.insert (output.end(), block.begin(), block.end());

            if (tangents != nullptr)
            {
                performer.copyTangentOutputFrames (seededLane, out, block.data(), blockSize);
                tangents->insert (tangents->end(), block.begin(), block.end());

                if (unseeded != nullptr)
                {
                    performer.copyTangentOutputFrames (unseededLane, out, block.data(), blockSize);
                    unseeded->insert (unseeded->end(), block.begin(), block.end());
                }
            }
        }

        return output;
    }
};

static const FiniteDifferenceCase finiteDifferenceCases[] =
{
    // --- the transcendental intrinsics -------------------------------------
    { "Exp_Float64",      true,  0.7, 1.0e-5, 1.0e-6, "", "out <- exp (-p * x);" },
    { "Exp_Float32",      false, 0.7, 1.0e-2, 2.0e-3, "", "out <- float64 (exp (-p * float32 (x)));" },
    { "Sqrt_Float64",     true,  0.7, 1.0e-5, 1.0e-6, "", "out <- sqrt (p + x);" },
    { "Sqrt_Float32",     false, 0.7, 1.0e-2, 2.0e-3, "", "out <- float64 (sqrt (p + float32 (x)));" },
    { "Pow_Base",         true,  0.7, 1.0e-5, 1.0e-6, "", "out <- pow (p + x, 1.7);" },
    { "Pow_Exponent",     true,  0.7, 1.0e-5, 1.0e-6, "", "out <- pow (2.0, p * x);" },
    { "Pow_Both",         true,  0.7, 1.0e-5, 1.0e-6, "", "out <- pow (p + x, p);" },
    { "Pow_Float32",      false, 0.7, 1.0e-2, 2.0e-3, "", "out <- float64 (pow (2.0f, p * float32 (x)));" },
    { "Pow_SquareOfSum",  true,  0.7, 1.0e-5, 1.0e-6, "", "out <- pow (2.0 * p * x, 2.0);" },
    { "Sin_Float64",      true,  0.7, 1.0e-5, 1.0e-6, "", "out <- sin (3.0 * p * x);" },
    { "Sin_Float32",      false, 0.7, 1.0e-2, 2.0e-3, "", "out <- float64 (sin (3.0f * p * float32 (x)));" },
    { "Cos_Float64",      true,  0.7, 1.0e-5, 1.0e-6, "", "out <- cos (3.0 * p * x);" },
    { "Tan_Float64",      true,  0.7, 1.0e-5, 1.0e-6, "", "out <- tan (p * x);" },
    { "Tanh_Float64",     true,  0.7, 1.0e-5, 1.0e-6, "", "out <- tanh (p * x);" },
    { "Tanh_Float32",     false, 0.7, 1.0e-2, 2.0e-3, "", "out <- float64 (tanh (p * float32 (x)));" },
    { "Log_Float64",      true,  0.7, 1.0e-5, 1.0e-6, "", "out <- log (p + x);" },
    { "Log_Float32",      false, 0.7, 1.0e-2, 2.0e-3, "", "out <- float64 (log (p + float32 (x)));" },
    { "Log10_Float64",    true,  0.7, 1.0e-5, 1.0e-6, "", "out <- log10 (p + x);" },

    // --- the shapes the Glia engines build from them -------------------------
    // Harmony Engine dials: lo * exp (d * log (hi / lo))
    { "ExpOfLog_Dial",    true,  0.7, 1.0e-5, 1.0e-6, "", "out <- 0.5 * exp (p * log (4.0 * x + 1.0));" },
    // Groove Mixer's sigmoid
    { "Sigmoid",          true,  0.7, 1.0e-5, 1.0e-6, "", "out <- (2.0 / (1.0 + exp (-p * x))) - 1.0;" },
    // a leak whose coefficient goes through exp every frame, carried in state
    { "ExpLeak_State",    true,  1.0, 1.0e-5, 1.0e-6, "    float64 y;",
      "y = (y + 0.01) * exp (-1.0 / (p * 100.0)); out <- y;" },
    // the same program, differentiated on a knob that never touches the exp
    { "ExpLeak_OtherKnob", false, 1.0, 1.0e-2, 2.0e-3, "    float64 y;",
      "y = (y + 0.01) * exp (-1.0 / (q * 100.0)); out <- y / (float64 (p) + 0.5);" },
    // Neuron / Accumulator: coef = exp (-1 / (tau * fs)), recomputed when the knob moves
    { "CachedExpCoefficient_Float32Knob", false, 5.0, 1.0e-2, 2.0e-3,
      "    float32 cachedSource = -1.0e30f;\n    float64 coefficient;\n    float64 v;",
      "if (p != cachedSource) { cachedSource = p; coefficient = exp (-1.0 / (float64 (p) * 0.001 * processor.frequency)); }"
      " v = v * coefficient + x * (1.0 - coefficient); out <- v;" },
    { "CachedExpCoefficient_Float64Knob", true, 5.0, 1.0e-4, 1.0e-6,
      "    float64 cachedSource = -1.0e30;\n    float64 coefficient;\n    float64 v;",
      "if (p != cachedSource) { cachedSource = p; coefficient = exp (-1.0 / (p * 0.001 * processor.frequency)); }"
      " v = v * coefficient + x * (1.0 - coefficient); out <- v;" },
    // Neuron: timeDelta * (pow (2.0, tau) - 1.0), cached
    { "CachedPowCoefficient", false, 0.5, 1.0e-2, 2.0e-3,
      "    float32 cachedSource = -1.0e30f;\n    float64 rate;\n    float64 v;",
      "if (p != cachedSource) { cachedSource = p; rate = 0.02 * (pow (2.0, float64 (p)) - 1.0); }"
      " v += rate * (x - v); out <- v;" },

    // --- integer and bool state next to an active float ----------------------
    { "BoolStateMember",  true,  0.7, 1.0e-5, 1.0e-6, "    float64 acc;\n    bool high;",
      "if (! high && x > 0.6) acc += p; high = high ? x >= 0.5 : x > 0.6; acc *= 0.99; out <- acc * exp (-x);" },
    { "IntegerCounter",   true,  0.7, 1.0e-5, 1.0e-6, "    int count;\n    float64 acc;",
      "count = (count + 1) % 7; acc += p * float64 (count); out <- acc * 0.01 + float64 (int (x * 10.0)) * sqrt (p);" },
    { "RoundToIntAndLerp", true, 0.7, 1.0e-5, 1.0e-6, "",
      "out <- float64 (roundToInt (p * 3.3)) + lerp (x, 2.0 * x, p) + exp (p);" },

    // --- kinks, away from the kink ---------------------------------------
    { "MinMaxClampAbsSelect_Float64", true, 0.7, 1.0e-5, 1.0e-6, "",
      "out <- min (p * x, 2.0) + max (p, 0.1) * x + clamp (p * x, -1.0, 1.0) + abs (p - 3.0) + (x > 0.6 ? p * p : p) + exp (p);" },
    { "MinMaxClampAbsSelect_Float32", false, 0.7, 1.0e-2, 2.0e-3, "",
      "let xf = float32 (x); out <- float64 (min (p * xf, 2.0f) + max (p, 0.1f) * xf + clamp (p * xf, -1.0f, 1.0f) + abs (p - 3.0f) + (xf > 0.6f ? p * p : p) + exp (p));" },
    { "ClampedOut_IsFlat", true, 0.7, 1.0e-5, 1.0e-6, "",
      "out <- clamp (10.0 * p + x, 0.0, 1.0) + max (p, 2.0) + exp (-x);", true },
    { "CeilFloor_AreFlat", true, 0.7, 1.0e-5, 1.0e-6, "",
      "out <- ceil (p * 3.3) + floor (p * 7.1) + exp (-x);", true },
    { "Remainder",        true,  0.7, 1.0e-5, 1.0e-6, "",
      "out <- remainder (p * 5.0 + x, 2.0) + sqrt (p);" },

    // --- vectors (the Groove Mixer's matrix) --------------------------------
    { "VectorDotAndSum",  true,  0.7, 1.0e-5, 1.0e-6, "",
      "float64[4] w = (p, 2.0 * p, x, exp (p)); float64[4] c = (x, 1.0, 2.0, 3.0); let v = float64<4> (p, x, p * x, sqrt (p)); out <- std::matrix::dot (w, c) + sum (v);" },
};

inline void runFiniteDifferenceTests (choc::test::TestProgress& progress)
{
    for (auto& c : finiteDifferenceCases)
    {
        for (int optimisationLevel : { -1, 4 })
        {
            choc::test::ScopedTest test (progress, std::string ("FiniteDifference_") + c.name + (optimisationLevel == 4 ? "_O4" : ""));

            FiniteDifferenceProgram plain (c, 0, optimisationLevel), lanes (c, 2, optimisationLevel);

            if (! plain.ok || ! lanes.ok)
            {
                CHOC_FAIL ("Failed to build: " + plain.messages.toString() + lanes.messages.toString());
                continue;
            }

            // the step actually taken, after a float32 knob has rounded it
            auto round = [&] (double v)  { return c.paramIsFloat64 ? v : double (static_cast<float> (v)); };
            const auto upper = round (c.value + c.step), lower = round (c.value - c.step);

            auto above = plain.run (upper, nullptr, nullptr);
            auto below = plain.run (lower, nullptr, nullptr);
            auto reference = plain.run (c.value, nullptr, nullptr);

            std::vector<double> tangent, unseeded;
            auto output = lanes.run (c.value, std::addressof (tangent), std::addressof (unseeded));

            double maxFD = 0, maxError = 0, maxUnseeded = 0, maxOutputError = 0, maxOutput = 0;
            bool finite = true;
            uint32_t worstFrame = 0;

            for (uint32_t f = 0; f < FiniteDifferenceProgram::numFrames; ++f)
            {
                const auto fd = (above[f] - below[f]) / (upper - lower);
                finite = finite && std::isfinite (tangent[f]) && std::isfinite (unseeded[f]) && std::isfinite (output[f]);
                maxFD = std::max (maxFD, std::abs (fd));
                maxOutput = std::max (maxOutput, std::abs (reference[f]));
                maxOutputError = std::max (maxOutputError, std::abs (output[f] - reference[f]));
                maxUnseeded = std::max (maxUnseeded, std::abs (unseeded[f]));

                if (auto e = std::abs (tangent[f] - fd); e > maxError || ! (e == e))
                {
                    maxError = e == e ? e : 1.0e300;
                    worstFrame = f;
                }
            }

            const auto describe = [&]
            {
                const auto fd = (above[worstFrame] - below[worstFrame]) / (upper - lower);
                return std::string (c.name) + ": frame " + std::to_string (worstFrame)
                        + " tangent " + std::to_string (tangent[worstFrame])
                        + " finite difference " + std::to_string (fd)
                        + " (largest finite difference " + std::to_string (maxFD) + ")";
            };

            if (! finite)
                CHOC_FAIL ("Non-finite tangent or output. " + describe());

            // the lane build runs the same program
            if (! (maxOutputError <= 1.0e-6 * std::max (maxOutput, 1.0e-12)))
                CHOC_FAIL ("The lane build's own output differs from the plain build's. " + describe());

            if (c.expectZero)
            {
                if (! (maxFD == 0.0 && maxError == 0.0))
                    CHOC_FAIL ("Expected a zero derivative. " + describe());
            }
            else
            {
                if (! (maxFD > 1.0e-3))
                    CHOC_FAIL ("The case does not exercise the knob. " + describe());

                if (! (maxError <= c.tolerance * maxFD))
                    CHOC_FAIL ("Tangent and finite difference disagree. " + describe());
            }

            if (! (maxUnseeded == 0.0))
                CHOC_FAIL ("The unseeded lane is not zero. " + describe());
        }
    }
}

//==============================================================================
/// Coefficients cached behind a "has the knob moved?" test, the way the Glia
/// nodes hold theirs (`if (tau != cachedTauSrc) { cachedTauSrc = tau; ... exp ... }`).
///
/// A shadow trainer restores a state snapshot of the live program, in which
/// every such cache is warm, clears the lanes, seeds a knob and advances. The
/// branch that then runs never reads the knob, so without help the lane of the
/// coefficient stays exactly zero while a finite difference (whose perturbed
/// runs do move the knob, and so do recompute the coefficient) is not.
/// advanceWithTangents() therefore makes sure that a freshly seeded endpoint
/// presents a changed value on its first frame: a knob the program would see
/// bit-identical to the one it saw last is moved to the neighbouring float
/// (see LLVMPerformer::deliverPendingSeeds). These tests pin that, in every
/// order a host can set, seed and restore.
static std::string makeWarmCacheSource (bool float64Knob, bool asGraph, const char* offset)
{
    const std::string type = float64Knob ? "float64" : "float32";

    auto source = "processor WarmCache" + std::string (asGraph ? "" : " [[ main ]]") + "\n{\n"
                    "    input stream float64 in;\n    output stream float64 out;\n"
                    "    input value " + type + " p;\n\n"
                    "    " + type + " cachedSource = " + (float64Knob ? "-1.0e30" : "-1.0e30f") + ";\n"
                    "    float64 coefficient;\n    float64 v;\n\n"
                    "    void main()\n    {\n        loop\n        {\n"
                    "            if (p != cachedSource) { cachedSource = p; coefficient = exp (-1.0 / ((float64 (p) + " + offset + ") * 0.001 * processor.frequency)); }\n"
                    "            v = v * coefficient + in * (1.0 - coefficient);\n"
                    "            out <- v;\n            advance();\n        }\n    }\n}\n";

    if (asGraph)
        source += "graph WarmCacheGraph [[ main ]]\n{\n"
                  "    input stream float64 in;\n    output stream float64 out;\n"
                  "    input value " + type + " p;\n\n"
                  "    node cell = WarmCache;\n"
                  "    connection { in -> cell.in; p -> cell.p; cell.out -> out; }\n}\n";

    return source;
}

struct WarmCacheProgram
{
    cmaj::Engine engine;
    cmaj::EndpointHandle in = {}, out = {}, p = {};
    bool float64Knob = false;

    static constexpr uint32_t blockSize = 32;

    bool build (const std::string& source, bool isFloat64, uint32_t width, int optimisationLevel, cmaj::DiagnosticMessageList& messages)
    {
        float64Knob = isFloat64;
        engine = cmaj::Engine::create();
        cmaj::Program program;

        if (! program.parse (messages, "Test.cmajor", source))
            return false;

        engine.setBuildSettings (cmaj::BuildSettings().setFrequency (48000.0).setMaxBlockSize (blockSize)
                                                      .setOptimisationLevel (optimisationLevel).setTangentWidth (width));

        if (! engine.load (messages, program, {}, {}))
            return false;

        in = engine.getEndpointHandle ("in");
        out = engine.getEndpointHandle ("out");
        p = engine.getEndpointHandle ("p");
        return engine.link (messages, {});
    }

    void setKnob (cmaj::Performer& performer, double value) const
    {
        if (float64Knob)
            performer.setInputValue (p, value, 0);
        else
            performer.setInputValue (p, static_cast<float> (value), 0);
    }

    /// One block of a constant input; `knob` is sent first unless it is null.
    std::vector<double> runBlock (cmaj::Performer& performer, const double* knob, bool withTangents) const
    {
        std::vector<double> input (blockSize, 1.0), block (blockSize);
        performer.setBlockSize (blockSize);

        if (knob != nullptr)
            setKnob (performer, *knob);

        performer.setInputFrames (in, input.data(), blockSize);

        if (withTangents)
            performer.advanceWithTangents();
        else
            performer.advance();

        performer.copyOutputFrames (out, block.data(), blockSize);
        return block;
    }

    std::vector<double> lane (cmaj::Performer& performer, uint32_t index) const
    {
        std::vector<double> tangent (blockSize);
        performer.copyTangentOutputFrames (index, out, tangent.data(), blockSize);
        return tangent;
    }
};

inline void runWarmCacheTests (choc::test::TestProgress& progress)
{
    struct Case { const char* name; bool float64Knob, asGraph; double knob; const char* offset; };

    static constexpr Case cases[] =
    {
        { "Float32",            false, false, 5.0, "0.0" },
        { "Float64",            true,  false, 5.0, "0.0" },
        { "Float32_GraphLevel", false, true,  5.0, "0.0" },
        { "Float64_GraphLevel", true,  true,  5.0, "0.0" },
        { "Float32_KnobAHairOffZero", false, false, 1.0e-3, "5.0" },
        { "Float64_KnobAHairOffZero", true,  false, 1.0e-3, "5.0" },
    };

    for (auto& c : cases)
    {
        for (int optimisationLevel : { -1, 4 })
        {
            choc::test::ScopedTest test (progress, std::string ("SeedAfterWarmRestoreReachesTheCache_") + c.name + (optimisationLevel == 4 ? "_O4" : ""));

            const auto source = makeWarmCacheSource (c.float64Knob, c.asGraph, c.offset);
            cmaj::DiagnosticMessageList messages;
            WarmCacheProgram plain, lanes;

            if (! plain.build (source, c.float64Knob, 0, optimisationLevel, messages)
                 || ! lanes.build (source, c.float64Knob, 2, optimisationLevel, messages))
            {
                CHOC_FAIL ("Failed to build the warm-cache programs: " + messages.toString());
                continue;
            }

            const double knob = c.knob, step = 1.0e-2;
            const auto round = [&] (double v)  { return c.float64Knob ? v : double (static_cast<float> (v)); };
            const double upper = round (knob + step), lower = round (knob - step);

            // the live program: three blocks, every cache warm, then one more
            auto live = plain.engine.createPerformer();

            for (int b = 0; b < 3; ++b)
                plain.runBlock (live, std::addressof (knob), false);

            const auto snapshot = live.getState();
            const auto reference = plain.runBlock (live, nullptr, false);
            const auto snapshotAfterOneMoreBlock = live.getState();

            // what the next block does for knob +- step, from a snapshot
            struct Expected { std::vector<double> fd; double largest = 0; };

            const auto finiteDifferenceFrom = [&] (const std::vector<uint8_t>& state)
            {
                auto above = plain.engine.createPerformer(), below = plain.engine.createPerformer();
                above.restoreState (state);
                below.restoreState (state);
                const auto a = plain.runBlock (above, std::addressof (upper), false);
                const auto b = plain.runBlock (below, std::addressof (lower), false);
                Expected e;

                for (uint32_t f = 0; f < WarmCacheProgram::blockSize; ++f)
                {
                    e.fd.push_back ((a[f] - b[f]) / (upper - lower));
                    e.largest = std::max (e.largest, std::abs (e.fd.back()));
                }

                return e;
            };

            const auto expected = finiteDifferenceFrom (snapshot);
            const auto expectedAfterOneMoreBlock = finiteDifferenceFrom (snapshotAfterOneMoreBlock);
            CHOC_EXPECT_TRUE (expected.largest > 1.0e-6);

            const auto check = [&] (const char* what, const std::vector<double>& tangent, const Expected& e)
            {
                double maxError = 0;

                for (uint32_t f = 0; f < WarmCacheProgram::blockSize; ++f)
                    maxError = std::isfinite (tangent[f]) ? std::max (maxError, std::abs (tangent[f] - e.fd[f])) : 1.0e300;

                if (! (maxError <= 2.0e-3 * e.largest))
                    CHOC_FAIL (std::string (what) + ": the lane misses the cached coefficient. Largest |tangent - finite difference| "
                                 + std::to_string (maxError) + ", largest |finite difference| " + std::to_string (e.largest)
                                 + ", tangent at the last frame " + std::to_string (tangent.back())
                                 + ", finite difference there " + std::to_string (e.fd.back()));
            };

            const auto checkPrimal = [&] (const char* what, const std::vector<double>& output)
            {
                // the seed may move the knob to the neighbouring float, no further
                for (uint32_t f = 0; f < WarmCacheProgram::blockSize; ++f)
                    if (! (std::abs (output[f] - reference[f]) <= 1.0e-6 * std::max (std::abs (reference[f]), 1.0e-12)))
                    {
                        CHOC_FAIL (std::string (what) + ": seeding disturbed the program's own output");
                        break;
                    }
            };

            const auto restored = [&]
            {
                auto shadow = lanes.engine.createPerformer();
                shadow.restoreState (snapshot);
                return shadow;
            };

            {
                // the trainer's order: restore, clear, seed, advance
                auto shadow = restored();
                shadow.clearTangents();
                shadow.seedTangent (0, lanes.p, 1.0);
                const auto output = lanes.runBlock (shadow, nullptr, true);
                check ("restore, seed, advance", lanes.lane (shadow, 0), expected);
                checkPrimal ("restore, seed, advance", output);

                // ...and a second window on the same performer: the first seed must
                // not have used up the one way of reaching the cache
                shadow.clearTangents();
                shadow.seedTangent (0, lanes.p, 1.0);
                lanes.runBlock (shadow, nullptr, true);
                check ("a second seed on the same performer", lanes.lane (shadow, 0), expectedAfterOneMoreBlock);
            }

            {
                // the host re-sends the unchanged knob, then seeds
                auto shadow = restored();
                lanes.setKnob (shadow, knob);
                shadow.clearTangents();
                shadow.seedTangent (0, lanes.p, 1.0);
                const auto output = lanes.runBlock (shadow, nullptr, true);
                check ("restore, set the same value, seed, advance", lanes.lane (shadow, 0), expected);
                checkPrimal ("restore, set the same value, seed, advance", output);
            }

            {
                // the host seeds, then re-sends the unchanged knob with the block
                auto shadow = restored();
                shadow.clearTangents();
                shadow.seedTangent (0, lanes.p, 1.0);
                const auto output = lanes.runBlock (shadow, std::addressof (knob), true);
                check ("restore, seed, set the same value, advance", lanes.lane (shadow, 0), expected);
                checkPrimal ("restore, seed, set the same value, advance", output);
            }

            {
                // two lanes seeded on the same knob: two seed calls before one advance
                auto shadow = restored();
                shadow.clearTangents();
                shadow.seedTangent (0, lanes.p, 1.0);
                shadow.seedTangent (1, lanes.p, 1.0);
                lanes.runBlock (shadow, nullptr, true);
                check ("two seeds before the advance, lane 0", lanes.lane (shadow, 0), expected);
                check ("two seeds before the advance, lane 1", lanes.lane (shadow, 1), expected);
            }

            {
                // seeded before the restore: the seed is still owed to the program
                auto shadow = lanes.engine.createPerformer();
                shadow.clearTangents();
                shadow.seedTangent (0, lanes.p, 1.0);
                shadow.restoreState (snapshot);
                lanes.runBlock (shadow, nullptr, true);
                check ("seed, restore, advance", lanes.lane (shadow, 0), expected);
            }
        }
    }

    for (bool float64Knob : { false, true })
    {
        // A knob at exactly zero is not moved by a seed (zero is a switch in too
        // many programs: see runSeedEdgeTests), so after a warm restore the
        // change test in front of a cached coefficient does not fire and its
        // lane stays exactly zero. Pinned so that the limit is a decision and
        // not a surprise: a learner starts such a knob a hair off zero (the
        // KnobAHairOffZero cases above). Seeded cold, the first frame computes
        // the coefficient anyway and the lane is right.
        choc::test::ScopedTest test (progress, std::string ("SeedAtZeroAfterWarmRestoreMissesTheCache_") + (float64Knob ? "Float64" : "Float32"));

        const auto source = makeWarmCacheSource (float64Knob, false, "5.0");
        cmaj::DiagnosticMessageList messages;
        WarmCacheProgram plain, lanes;

        if (! plain.build (source, float64Knob, 0, -1, messages) || ! lanes.build (source, float64Knob, 2, -1, messages))
        {
            CHOC_FAIL ("Failed to build the warm-cache programs: " + messages.toString());
            continue;
        }

        const double zero = 0.0, step = 1.0e-2, upper = step, lower = -step;
        auto live = plain.engine.createPerformer();

        for (int b = 0; b < 3; ++b)
            plain.runBlock (live, std::addressof (zero), false);

        const auto snapshot = live.getState();
        const auto reference = plain.runBlock (live, nullptr, false);

        auto shadow = lanes.engine.createPerformer();
        shadow.restoreState (snapshot);
        shadow.clearTangents();
        shadow.seedTangent (0, lanes.p, 1.0);
        const auto output = lanes.runBlock (shadow, nullptr, true);
        const auto warmLane = lanes.lane (shadow, 0);

        for (uint32_t f = 0; f < WarmCacheProgram::blockSize; ++f)
        {
            if (output[f] != reference[f])
            {
                CHOC_FAIL ("Seeding a knob at zero changed the program's own output");
                break;
            }

            if (warmLane[f] != 0.0)
            {
                CHOC_FAIL ("The lane of a knob at zero behind a warm cache is " + std::to_string (warmLane[f]) + ": the knob was moved");
                break;
            }
        }

        // cold: the cache is filled on the first frame, with the seed in place
        auto above = plain.engine.createPerformer(), below = plain.engine.createPerformer();
        const auto a = plain.runBlock (above, std::addressof (upper), false);
        const auto b = plain.runBlock (below, std::addressof (lower), false);

        auto cold = lanes.engine.createPerformer();
        lanes.setKnob (cold, zero);
        cold.clearTangents();
        cold.seedTangent (0, lanes.p, 1.0);
        lanes.runBlock (cold, nullptr, true);
        const auto coldLane = lanes.lane (cold, 0);
        double largest = 0, maxError = 0;

        for (uint32_t f = 0; f < WarmCacheProgram::blockSize; ++f)
        {
            const auto fd = (a[f] - b[f]) / (upper - lower);
            largest = std::max (largest, std::abs (fd));
            maxError = std::max (maxError, std::abs (coldLane[f] - fd));
        }

        CHOC_EXPECT_TRUE (largest > 1.0e-6);
        CHOC_EXPECT_TRUE (maxError <= 2.0e-3 * largest);
    }

    {
        // What the seed does to a settled knob, exactly: `out = in * gain` with
        // an input of 1 shows the knob itself. The first frame after a seed sees
        // the neighbouring float (lowest mantissa bit toggled when that stays
        // inside the knob's range); a second seed returns to the original value,
        // so repeated windows do not drift. A knob at zero is left at zero.
        CHOC_TEST (SeedMovesASettledKnobToItsNeighbourAndBack)

        LinkedProgram gain (gainSource, "gain", 16, 1);

        if (! gain.ok)
        {
            CHOC_FAIL ("Failed to build the gain program with tangents: " + gain.messages.toString());
            return;
        }

        auto performer = gain.engine.createPerformer();
        const uint32_t numFrames = 8;
        std::vector<float> input (numFrames, 1.0f), output (numFrames), tangent (numFrames);

        const auto block = [&] (bool withTangents)
        {
            performer.setBlockSize (numFrames);
            performer.setInputFrames (gain.inHandle, input.data(), numFrames);

            if (withTangents)
                performer.advanceWithTangents();
            else
                performer.advance();

            performer.copyOutputFrames (gain.outHandle, output.data(), numFrames);
            performer.copyTangentOutputFrames (0, gain.outHandle, tangent.data(), numFrames);
        };

        const auto seededBlock = [&]
        {
            performer.clearTangents();
            performer.seedTangent (0, gain.paramHandle, 1.0);
            block (true);
        };

        const auto expectAll = [&] (float expectedOutput)
        {
            for (uint32_t i = 0; i < numFrames; ++i)
            {
                CHOC_EXPECT_TRUE (output[i] == expectedOutput);
                CHOC_EXPECT_NEAR (tangent[i], 1.0f, 1.0e-6f);
            }
        };

        performer.setInputValue (gain.paramHandle, 0.5f, 0);
        block (false);
        CHOC_EXPECT_TRUE (output[0] == 0.5f);

        seededBlock();
        expectAll (std::nextafter (0.5f, 1.0f));
        seededBlock();
        expectAll (0.5f);

        // an unseeded block leaves the knob where it is
        block (true);
        CHOC_EXPECT_TRUE (output[0] == 0.5f);

        performer.setInputValue (gain.paramHandle, 0.0f, 0);
        block (false);
        CHOC_EXPECT_TRUE (output[0] == 0.0f);

        seededBlock();
        expectAll (0.0f);
        seededBlock();
        expectAll (0.0f);
    }
}

//==============================================================================
/// Programs that took the host process down while *linking* with tangent
/// lanes, each linked at 1, 2, 3, 4, 8 and 16 lanes (8 is what the Glia
/// plug-in's trainer asks for) and at the default level, -O4 and -O0, and
/// checked against a finite difference with the last lane seeded.
///
/// PatternFill: a loop that fills an array with a non-zero constant becomes a
/// `memset_pattern16` call on macOS (LLVM's loop-idiom pass, in the
/// simplification that runs before differentiation). Enzyme's forward mode
/// built the shadow memset with a builder that still pointed into the function
/// it was differentiating *from*, so the derivative lacked it (stale tangents
/// in the filled memory) and the module held an instruction that referred to
/// a value of another function: `BasicAliasAnalysis.cpp:889` "doesn't support
/// interprocedural queries" at -O1 and above, `ValueMapper.cpp:985`
/// "Referenced value not in value map!" at -O0, at any width (the Glia Shake
/// and Snare instruments; the Harmony Engine's lanes were silently wrong for
/// the same reason). Enzyme patch 5 in GLIA-PATCHES.md.
///
/// SearchedVectorSlot, MaskedVectorSlot and LongSlotUpdate: vector elements
/// written at a computed index (`v.at (best) = x`, `v[wrap<60> (i)] = x`).
/// LLVM 20's VectorCombine asserts (`VectorCombine.cpp:1211`, "freeze() not
/// called with ToFreeze being set") on a load / insertelement / store of one
/// vector whose index is a `urem` or `and` of a value that may be poison, when
/// it cannot show that nothing wrote to the vector in between, which includes
/// more than 30 instructions separating the load from the store. That is an
/// LLVM defect and does not need lanes: LongSlotUpdate aborts a build
/// *without* them at -O1 and above (which is why it never builds one here),
/// on a compiler built without Enzyme too. Lanes make it likelier, since
/// every lane's shadow load, insert and store go in between: the Glia Harmony
/// Engine reached it at 8 lanes, and then, when the index was only frozen, at
/// 16. Tangent builds now store such an element straight into its slot
/// (LLVMCodeGenerator::addAssignToReference), so the triple never forms. The
/// first two programs have the shape but do not reach the assertion
/// themselves; LongSlotUpdate does on a compiler with neither fix. The
/// Harmony Engine rig at 16 lanes is too large to keep here (run it with the
/// benchmark below: CMAJ_TANGENT_BENCH_WIDTH=1,8,16).
static const FiniteDifferenceCase linkWidthCases[] =
{
    { "PatternFill", true, 0.7, 1.0e-5, 1.0e-6,
      "float64[3] gains; int counter;",
      "if (counter == 0) { for (wrap<3> i) gains[i] = 1.0; } gains[1] = gains[1] * 0.5 + p * x; out <- gains[0] * p + gains[1] + gains[2]; counter = (counter + 1) % 8;" },

    { "SearchedVectorSlot", true, 0.7, 1.0e-5, 1.0e-6,
      "float64<60> level, noteOn; int cursor;",
      "level.at (cursor) = level.at (cursor) * 0.5 + x * p; int best = -1; float64 bestValue = 0.05;"
      " for (wrap<60> k) { if (level[k] > bestValue) { bestValue = level[k]; best = int (k); } }"
      " if (best >= 0) { noteOn.at (best) = max (bestValue * p, 1.0e-300); level.at (best) = level.at (best) * 0.75; }"
      " out <- noteOn[0] + noteOn[7] + noteOn[14] + level[21]; cursor = (cursor + 7) % 60;" },

    { "MaskedVectorSlot", true, 0.7, 1.0e-5, 1.0e-6,
      "float64<60> level; int cursor;",
      "let note = wrap<60> (cursor & 2147483647); level[note] = level[note] * 0.5 + x * p; out <- level[note] + level[0]; cursor = cursor + 7;" },

    // The reduced VectorCombine.cpp:1211 case (review, 2026-11-19): a slot of a
    // power-of-two vector read, taken through twelve straight-line steps (36
    // instructions) and written back at the same wrapped index. A build
    // *without* lanes aborts at -O1 and above (see the comment above), so this
    // case never builds one: its reference is a one-lane build's advance().
    { "LongSlotUpdate", true, 0.7, 1.0e-5, 1.0e-6,
      "float64<8> v; int cursor;",
      "let i = wrap<8> (cursor); var y = v[i];"
      " y = y * p + x * 0.50; y = y * p + x * 0.51; y = y * p + x * 0.52; y = y * p + x * 0.53;"
      " y = y * p + x * 0.54; y = y * p + x * 0.55; y = y * p + x * 0.56; y = y * p + x * 0.57;"
      " y = y * p + x * 0.58; y = y * p + x * 0.59; y = y * p + x * 0.60; y = y * p + x * 0.61;"
      " v[i] = y; out <- y; cursor = cursor + 1;", false, true },
};

inline void runLinkWidthTests (choc::test::TestProgress& progress)
{
    for (auto& c : linkWidthCases)
    {
        for (int optimisationLevel : { -1, 4, 0 })
        {
            choc::test::ScopedTest test (progress, std::string ("LinksAtEveryWidth_") + c.name
                                                     + (optimisationLevel == 4 ? "_O4" : optimisationLevel == 0 ? "_O0" : ""));

            FiniteDifferenceProgram plain (c, c.plainBuildAborts ? 1 : 0, optimisationLevel);

            if (! plain.ok)
            {
                CHOC_FAIL ("Failed to build: " + plain.messages.toString());
                continue;
            }

            const auto above = plain.run (c.value + c.step, nullptr, nullptr);
            const auto below = plain.run (c.value - c.step, nullptr, nullptr);

            for (uint32_t width : { 1u, 2u, 3u, 4u, 8u, 16u })
            {
                FiniteDifferenceProgram lanes (c, width, optimisationLevel);

                if (! lanes.ok)
                {
                    CHOC_FAIL ("Failed to link with " + std::to_string (width) + " lanes: " + lanes.messages.toString());
                    continue;
                }

                // the last lane carries the seed; the first, when there is another, must stay zero
                std::vector<double> tangent, unseeded;
                lanes.run (c.value, std::addressof (tangent), width > 1 ? std::addressof (unseeded) : nullptr, width - 1, 0);

                double maxFD = 0, maxError = 0, maxUnseeded = 0;

                for (uint32_t f = 0; f < FiniteDifferenceProgram::numFrames; ++f)
                {
                    const auto fd = (above[f] - below[f]) / (2.0 * c.step);
                    maxFD = std::max (maxFD, std::abs (fd));
                    maxError = std::isfinite (tangent[f]) ? std::max (maxError, std::abs (tangent[f] - fd)) : 1.0e300;

                    if (width > 1)
                        maxUnseeded = std::max (maxUnseeded, std::abs (unseeded[f]));
                }

                if (! (maxFD > 1.0e-3))
                    CHOC_FAIL ("The case does not exercise the knob");

                if (! (maxError <= c.tolerance * maxFD))
                    CHOC_FAIL ("Width " + std::to_string (width) + ": tangent and finite difference disagree by "
                                 + std::to_string (maxError) + " (largest finite difference " + std::to_string (maxFD) + ")");

                if (! (maxUnseeded == 0.0))
                    CHOC_FAIL ("Width " + std::to_string (width) + ": the unseeded lane is not zero");
            }
        }
    }
}

/// Seeding must not disturb the program. seedTangent() re-sends a settled
/// endpoint's own value so that a graph copies the seed into its nodes; before
/// the fix it re-sent the value slot's contents even while a ramp was pending
/// on the endpoint. An instantaneous setInputValue() is a one-frame ramp, so a
/// host that set a knob and seeded it before the next advance had the knob
/// thrown back to its previous value (0 on a fresh performer): the lanes then
/// described a different program (NaN where that value divides, as in
/// `exp (-1 / (tau * fs))`), which is what the 2026-10-29 "intrinsics return
/// zero" measurements were.
inline void runSeedingTests (choc::test::TestProgress& progress)
{
    for (auto* source : { gainSource, graphGainSource })
    {
        choc::test::ScopedTest test (progress, source == gainSource ? "SeedAfterSetKeepsTheKnob" : "SeedAfterSetKeepsTheKnob_GraphLevel");

        LinkedProgram gain (source, "gain", 16, 1);

        if (! gain.ok)
        {
            CHOC_FAIL ("Failed to build the gain program with tangents: " + gain.messages.toString());
            continue;
        }

        auto performer = gain.engine.createPerformer();
        const uint32_t numFrames = 8;
        std::vector<float> input { 1, 2, 3, 4, 5, 6, 7, 8 };
        std::vector<float> output (numFrames), tangent (numFrames);

        // the knob is sent, then seeded, and only then does the program advance
        performer.setBlockSize (numFrames);
        performer.setInputValue (gain.paramHandle, 0.5f, 0);
        CHOC_EXPECT_EQ ((int) performer.clearTangents(), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) performer.seedTangent (0, gain.paramHandle, 1.0), (int) cmaj::Result::Ok);

        for (int block = 0; block < 2; ++block)
        {
            performer.setBlockSize (numFrames);
            performer.setInputFrames (gain.inHandle, input.data(), numFrames);
            CHOC_EXPECT_EQ ((int) performer.advanceWithTangents(), (int) cmaj::Result::Ok);
            performer.copyOutputFrames (gain.outHandle, output.data(), numFrames);
            performer.copyTangentOutputFrames (0, gain.outHandle, tangent.data(), numFrames);

            for (uint32_t i = 0; i < numFrames; ++i)
            {
                CHOC_EXPECT_NEAR (output[i], input[i] * 0.5f, 1.0e-6f);   // the knob is where the host put it
                CHOC_EXPECT_NEAR (tangent[i], input[i], 1.0e-6f);         // d(out)/d(gain) = in
            }
        }
    }

    for (auto* source : { gainSource, graphGainSource })
    {
        choc::test::ScopedTest test (progress, source == gainSource ? "SeedLeavesAPendingRampAlone" : "SeedLeavesAPendingRampAlone_GraphLevel");

        LinkedProgram gain (source, "gain", 16, 1);

        if (! gain.ok)
        {
            CHOC_FAIL ("Failed to build the gain program with tangents: " + gain.messages.toString());
            continue;
        }

        auto performer = gain.engine.createPerformer();
        const uint32_t numFrames = 16, rampFrames = 8;
        std::vector<float> input (numFrames, 1.0f), output (numFrames), tangent (numFrames);

        // an eight-frame ramp from 0 to 1 is in flight when the seed arrives
        performer.setBlockSize (numFrames);
        performer.setInputValue (gain.paramHandle, 1.0f, rampFrames);
        CHOC_EXPECT_EQ ((int) performer.clearTangents(), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) performer.seedTangent (0, gain.paramHandle, 1.0), (int) cmaj::Result::Ok);

        performer.setInputFrames (gain.inHandle, input.data(), numFrames);
        CHOC_EXPECT_EQ ((int) performer.advanceWithTangents(), (int) cmaj::Result::Ok);
        performer.copyOutputFrames (gain.outHandle, output.data(), numFrames);
        performer.copyTangentOutputFrames (0, gain.outHandle, tangent.data(), numFrames);

        for (uint32_t i = 0; i < numFrames; ++i)
        {
            const auto expected = i < rampFrames ? float (i + 1) / float (rampFrames) : 1.0f;
            CHOC_EXPECT_NEAR (output[i], expected, 1.0e-6f);   // the ramp runs to its target
            CHOC_EXPECT_NEAR (tangent[i], 1.0f, 1.0e-6f);      // and the seed rides on it
        }
    }
}

//==============================================================================
/// A one-knob program for the seed-delivery edge cases: `body` is one frame,
/// `x` is the input sample (the tests feed 1.0) and it must write `out`. With
/// the body `out <- float64 (knob);` the output shows the knob itself, bit for
/// bit, so a test can say exactly where a seed left it.
struct KnobProbe
{
    cmaj::Engine engine;
    cmaj::EndpointHandle in = {}, out = {}, knob = {}, event = {};
    cmaj::DiagnosticMessageList messages;
    bool float64Knob = false, ok = false;

    static constexpr uint32_t blockSize = 8;

    KnobProbe (bool isFloat64, const char* annotation, const char* body,
               const char* members = "", int optimisationLevel = -1, uint32_t width = 1)
        : float64Knob (isFloat64)
    {
        const auto source = std::string ("processor Probe [[ main ]]\n{\n"
                                         "    input stream float64 in;\n    output stream float64 out;\n")
                             + "    input value " + (isFloat64 ? "float64" : "float32") + " knob" + annotation + ";\n"
                             + "    " + members + "\n"
                             + "    void main() { loop { let x = in; " + body + " advance(); } }\n}\n";

        engine = cmaj::Engine::create();
        cmaj::Program program;

        if (! program.parse (messages, "Test.cmajor", source))
            return;

        engine.setBuildSettings (cmaj::BuildSettings().setFrequency (48000.0).setMaxBlockSize (blockSize)
                                                      .setOptimisationLevel (optimisationLevel).setTangentWidth (width));

        if (! engine.load (messages, program, {}, {}))
            return;

        in = engine.getEndpointHandle ("in");
        out = engine.getEndpointHandle ("out");
        knob = engine.getEndpointHandle ("knob");

        if (source.find ("input event") != std::string::npos)
            event = engine.getEndpointHandle ("setLevel");

        ok = engine.link (messages, {});
    }

    void set (cmaj::Performer& performer, double value) const
    {
        if (float64Knob)
            performer.setInputValue (knob, value, 0);
        else
            performer.setInputValue (knob, static_cast<float> (value), 0);
    }

    /// One block of a constant input of 1; the lane (when asked for) is lane 0.
    std::vector<double> block (cmaj::Performer& performer, bool withTangents, std::vector<double>* lane = nullptr) const
    {
        std::vector<double> input (blockSize, 1.0), output (blockSize);
        performer.setBlockSize (blockSize);
        performer.setInputFrames (in, input.data(), blockSize);

        if (withTangents)
            performer.advanceWithTangents();
        else
            performer.advance();

        performer.copyOutputFrames (out, output.data(), blockSize);

        if (lane != nullptr)
        {
            lane->resize (blockSize);
            performer.copyTangentOutputFrames (0, out, lane->data(), blockSize);
        }

        return output;
    }

    /// clearTangents, seed lane 0 on the knob, one block with tangents.
    std::vector<double> seededBlock (cmaj::Performer& performer, std::vector<double>* lane = nullptr) const
    {
        performer.clearTangents();
        performer.seedTangent (0, knob, 1.0);
        return block (performer, true, lane);
    }
};

template <typename FloatType>
static bool allFramesHaveTheBitsOf (const std::vector<double>& frames, FloatType expected)
{
    for (auto f : frames)
    {
        const auto frame = static_cast<FloatType> (f);

        if (std::memcmp (std::addressof (frame), std::addressof (expected), sizeof (FloatType)) != 0)
            return false;
    }

    return ! frames.empty();
}

static std::string describeFrame (double v)
{
    char text[64];
    std::snprintf (text, sizeof (text), "%.17g", v);
    return text;
}

/// Where delivering a seed may put a settled knob (see JITInstance::deliverSeed
/// in cmaj_LLVMPerformer.cpp). Every one of these was a defect found by review
/// on 2026-11-19, when the rule was "toggle the lowest mantissa bit; swap zero
/// with the smallest normal number":
///
///  - a knob at the top of its declared range went one step *outside* it, past
///    the clamp that consumes it, and its lane read exactly zero (the Groove
///    Accumulator's Strictness at 1.0: `max (acc * (1 - strictness), 0)`);
///  - a knob at exactly zero became 1.18e-38, which is not zero to a program
///    that tests `knob == 0` or `knob > 0` (the Glia Neuron's Fatigue gate);
///  - an infinite knob became NaN (`inf - inf` in the ramp's increment);
///  - -FLT_MIN and the smallest denormal did not come back to their own bits
///    on the second seed;
///  - reset() left the lanes and the queue of undelivered seeds in place.
inline void runSeedEdgeTests (choc::test::TestProgress& progress)
{
    for (bool isFloat64 : { false, true })
    {
        choc::test::ScopedTest test (progress, std::string ("SeedAtARangeEdgeMovesTheKnobInward_") + (isFloat64 ? "Float64" : "Float32"));

        KnobProbe probe (isFloat64, " [[ min: 0.1, max: 2, init: 1 ]]", "out <- float64 (knob);");

        if (! probe.ok)
        {
            CHOC_FAIL ("Failed to build the probe: " + probe.messages.toString());
            continue;
        }

        const auto expectKnob = [&] (const char* what, const std::vector<double>& output, double expected)
        {
            if (! (isFloat64 ? allFramesHaveTheBitsOf (output, expected) : allFramesHaveTheBitsOf (output, static_cast<float> (expected))))
                CHOC_FAIL (std::string (what) + ": the knob is at " + describeFrame (output.back()) + ", expected " + describeFrame (expected));
        };

        const auto inward = [&] (double from, double towards) -> double
        {
            return isFloat64 ? std::nextafter (from, towards)
                             : static_cast<double> (std::nextafter (static_cast<float> (from), static_cast<float> (towards)));
        };

        const auto asKnob = [&] (double v)  { return isFloat64 ? v : static_cast<double> (static_cast<float> (v)); };

        for (double edge : { 2.0, 0.1 })
        {
            auto performer = probe.engine.createPerformer();
            probe.set (performer, edge);
            expectKnob ("settled", probe.block (performer, false), asKnob (edge));

            // the knob's neighbour on the inside of its range, never the one outside
            expectKnob (edge > 1.0 ? "seeded at the maximum" : "seeded at the minimum",
                        probe.seededBlock (performer), inward (asKnob (edge), 1.0));

            // and a second seed puts back exactly what the host set
            expectKnob ("seeded again", probe.seededBlock (performer), asKnob (edge));
        }
    }

    for (int optimisationLevel : { -1, 4 })
    {
        choc::test::ScopedTest test (progress, std::string ("SeedAtTheTopOfTheRangeKeepsTheGradient") + (optimisationLevel == 4 ? "_O4" : ""));

        // the Accumulator's Strictness, as the session has it: at its maximum,
        // consumed through `max (acc * (1 - strictness), 0)`
        KnobProbe probe (false, " [[ name: \"Strictness\", min: 0, max: 1, init: 1 ]]",
                         "out <- max (4.0 * x * (1.0 - float64 (knob)), 0.0);", "", optimisationLevel);

        if (! probe.ok)
        {
            CHOC_FAIL ("Failed to build the probe: " + probe.messages.toString());
            continue;
        }

        auto performer = probe.engine.createPerformer();
        probe.set (performer, 1.0);
        probe.block (performer, false);   // the knob is settled at its maximum when the seed arrives

        std::vector<double> lane;
        probe.seededBlock (performer, std::addressof (lane));

        // the derivative on the side of the range the knob can move to
        for (auto t : lane)
            if (! (std::abs (t + 4.0) <= 1.0e-6))
            {
                CHOC_FAIL ("The lane of a knob at the top of its range is " + describeFrame (t) + ", expected -4");
                break;
            }
    }

    {
        // Inward is not safe for every knob. A selector at the top of its range
        // (8 of the Groove + Harmony session's knobs: `[[ min: 0, max: 1, init: 1,
        // step: 1, discrete: true, text: "Harmony|Scale" ]]`) is consumed through
        // an integer cast, and 0.99999994 is option 0. A value annotated as a
        // choice is not moved at all; a whole number that moves in whole-number
        // steps (a MIDI note at 127) is not moved inward.
        CHOC_TEST (SeedLeavesChoicesAndWholeNumberStepsAtTheirEdge)

        struct Case { const char* annotation; double value; bool staysPut; };

        static constexpr Case cases[] =
        {
            { " [[ min: 0, max: 1, init: 1, step: 1, discrete: true, text: \"Harmony|Scale\" ]]", 1.0, true },
            { " [[ boolean: true, min: 0, max: 1, init: 0, step: 1 ]]", 1.0, true },
            { " [[ min: 0, max: 3, init: 0, text: \"A|B|C|D\" ]]", 3.0, true },
            { " [[ min: 0, max: 3, init: 0, text: \"A|B|C|D\" ]]", 2.0, true },    // a choice in the interior stays too
            { " [[ min: 0, max: 127, init: 60, step: 1 ]]", 127.0, true },
            { " [[ min: 0, max: 127, init: 60, step: 1 ]]", 60.0, false },          // interior: the bit toggle, upward for a whole number
            { " [[ min: 500, max: 20000, init: 1000, step: 0.5 ]]", 20000.0, false }, // a quantity at its maximum: inward
        };

        for (auto& c : cases)
        {
            KnobProbe truncated (false, c.annotation, "out <- float64 (int (knob));");
            KnobProbe exact (false, c.annotation, "out <- float64 (knob);");

            if (! truncated.ok || ! exact.ok)
            {
                CHOC_FAIL ("Failed to build the probes: " + truncated.messages.toString() + exact.messages.toString());
                continue;
            }

            if (c.staysPut || c.value < 127.0)
            {
                // whatever the seed does, the program must go on seeing the same option
                auto performer = truncated.engine.createPerformer();
                truncated.set (performer, c.value);
                truncated.block (performer, false);
                const auto seeded = truncated.seededBlock (performer);

                if (! allFramesHaveTheBitsOf (seeded, c.value))
                    CHOC_FAIL (std::string ("Seeding the knob") + c.annotation + " at " + describeFrame (c.value)
                                 + " made the program see option " + describeFrame (seeded.back()));
            }

            {
                auto performer = exact.engine.createPerformer();
                exact.set (performer, c.value);
                exact.block (performer, false);
                const auto seeded = exact.seededBlock (performer);
                const auto stayed = allFramesHaveTheBitsOf (seeded, static_cast<float> (c.value));

                if (stayed != c.staysPut)
                    CHOC_FAIL (std::string ("The knob") + c.annotation + " at " + describeFrame (c.value)
                                 + (stayed ? " was not moved by its seed" : " was moved by its seed to " + describeFrame (seeded.back())));

                CHOC_EXPECT_TRUE (seeded.back() >= 0.0 && seeded.back() <= 20000.0);   // never out of its range
                CHOC_EXPECT_TRUE (allFramesHaveTheBitsOf (exact.seededBlock (performer), static_cast<float> (c.value)));
            }
        }
    }

    for (bool isFloat64 : { false, true })
    {
        choc::test::ScopedTest test (progress, std::string ("SeedLeavesAKnobAtZeroWhereItIs_") + (isFloat64 ? "Float64" : "Float32"));

        // `knob == 0` selects a different program (a bypass); a seed must not flip it
        KnobProbe probe (isFloat64, " [[ min: 0, max: 1, init: 0 ]]",
                         isFloat64 ? "out <- (knob == 0.0 ? 1.0 : 0.25 + knob) * x + (knob > 0.0 ? 100.0 : 0.0);"
                                   : "out <- (knob == 0.0f ? 1.0 : 0.25 + float64 (knob)) * x + (knob > 0.0f ? 100.0 : 0.0);");

        KnobProbe plainKnob (isFloat64, " [[ min: -1, max: 1, init: 0 ]]", "out <- float64 (knob) * x;");

        if (! probe.ok || ! plainKnob.ok)
        {
            CHOC_FAIL ("Failed to build the probes: " + probe.messages.toString() + plainKnob.messages.toString());
            continue;
        }

        {
            auto performer = probe.engine.createPerformer();
            probe.set (performer, 0.0);
            const auto before = probe.block (performer, false);
            const auto seeded = probe.seededBlock (performer);
            CHOC_EXPECT_TRUE (allFramesHaveTheBitsOf (before, 1.0));

            if (! allFramesHaveTheBitsOf (seeded, 1.0))
                CHOC_FAIL ("Seeding a knob at zero changed the program's output from 1 to " + describeFrame (seeded.back()));
        }

        {
            // the value stays exactly zero, and the seed still reaches the arithmetic
            auto performer = plainKnob.engine.createPerformer();
            plainKnob.set (performer, 0.0);
            plainKnob.block (performer, false);

            std::vector<double> lane;
            const auto seeded = plainKnob.seededBlock (performer, std::addressof (lane));

            if (! allFramesHaveTheBitsOf (seeded, 0.0))
                CHOC_FAIL ("Seeding moved a knob at zero to " + describeFrame (seeded.back()));

            for (auto t : lane)
                CHOC_EXPECT_NEAR (t, 1.0, 1.0e-12);
        }
    }

    for (auto* source : { gainSource, graphGainSource })
    {
        // the same through a graph: the seed of a knob at zero still has to be
        // copied into the node (the copy runs only while a ramp is active)
        choc::test::ScopedTest test (progress, source == gainSource ? "SeedAtZeroReachesTheNode" : "SeedAtZeroReachesTheNode_GraphLevel");

        LinkedProgram gain (source, "gain", 16, 1);

        if (! gain.ok)
        {
            CHOC_FAIL ("Failed to build the gain program with tangents: " + gain.messages.toString());
            continue;
        }

        auto performer = gain.engine.createPerformer();
        const uint32_t numFrames = 8;
        std::vector<float> input { 1, 2, 3, 4, 5, 6, 7, 8 }, output (numFrames), tangent (numFrames);

        const auto block = [&] (bool withTangents)
        {
            performer.setBlockSize (numFrames);
            performer.setInputFrames (gain.inHandle, input.data(), numFrames);

            if (withTangents)
                performer.advanceWithTangents();
            else
                performer.advance();

            performer.copyOutputFrames (gain.outHandle, output.data(), numFrames);
        };

        performer.setInputValue (gain.paramHandle, 0.0f, 0);
        block (false);
        performer.clearTangents();
        performer.seedTangent (0, gain.paramHandle, 1.0);
        block (true);
        performer.copyTangentOutputFrames (0, gain.outHandle, tangent.data(), numFrames);

        for (uint32_t i = 0; i < numFrames; ++i)
        {
            CHOC_EXPECT_TRUE (output[i] == 0.0f);                 // the knob has not moved
            CHOC_EXPECT_NEAR (tangent[i], input[i], 1.0e-6f);     // d(out)/d(gain) = in
        }
    }

    for (bool isFloat64 : { false, true })
    {
        choc::test::ScopedTest test (progress, std::string ("SeedLeavesNonFiniteKnobsAlone_") + (isFloat64 ? "Float64" : "Float32"));

        KnobProbe probe (isFloat64, "", "out <- float64 (knob);");

        if (! probe.ok)
        {
            CHOC_FAIL ("Failed to build the probe: " + probe.messages.toString());
            continue;
        }

        for (double infinity : { std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity() })
        {
            auto performer = probe.engine.createPerformer();
            probe.set (performer, infinity);
            CHOC_EXPECT_TRUE (allFramesHaveTheBitsOf (probe.block (performer, false), infinity));

            for (int seeds = 0; seeds < 2; ++seeds)
            {
                const auto seeded = probe.seededBlock (performer);

                if (! allFramesHaveTheBitsOf (seeded, infinity))
                    CHOC_FAIL ("Seeding turned an infinite knob into " + describeFrame (seeded.back()));
            }
        }
    }

    {
        // the values next to zero: wherever the first seed puts the knob, it is
        // not zero, and the second seed returns the original bits
        CHOC_TEST (SeedReturnsTheSmallestKnobsToTheirOwnBits)

        KnobProbe probe (false, "", "out <- float64 (knob);");

        if (! probe.ok)
        {
            CHOC_FAIL ("Failed to build the probe: " + probe.messages.toString());
            return;
        }

        for (float tiny : { std::numeric_limits<float>::min(), -std::numeric_limits<float>::min(),
                            std::numeric_limits<float>::denorm_min(), -std::numeric_limits<float>::denorm_min() })
        {
            auto performer = probe.engine.createPerformer();
            probe.set (performer, tiny);

            if (! allFramesHaveTheBitsOf (probe.block (performer, false), tiny))
                continue;   // this processor flushes denormals: nothing to check

            const auto moved = probe.seededBlock (performer);
            CHOC_EXPECT_TRUE (moved.back() != 0.0 && std::signbit (moved.back()) == std::signbit (tiny));
            const auto back = probe.seededBlock (performer);

            if (! allFramesHaveTheBitsOf (back, tiny))
                CHOC_FAIL ("A knob at " + describeFrame (tiny) + " is at " + describeFrame (back.back()) + " after two seeds");
        }
    }

    {
        CHOC_TEST (ResetClearsTheLanesAndThePendingSeeds)

        KnobProbe smoother (true, " [[ min: 0, max: 1, init: 0.5 ]]", "acc = acc * 0.5 + knob * x; out <- acc;", "float64 acc;");
        KnobProbe probe (false, " [[ min: 0, max: 1, init: 0.5 ]]", "out <- float64 (knob);");

        if (! smoother.ok || ! probe.ok)
        {
            CHOC_FAIL ("Failed to build the probes: " + smoother.messages.toString() + probe.messages.toString());
            return;
        }

        {
            // a lane carried in the state, and the seed itself, do not survive reset()
            auto performer = smoother.engine.createPerformer();
            smoother.set (performer, 0.5);
            std::vector<double> lane;
            smoother.seededBlock (performer, std::addressof (lane));
            CHOC_EXPECT_TRUE (lane.back() > 1.9);

            performer.reset();
            smoother.set (performer, 0.5);
            smoother.block (performer, true, std::addressof (lane));

            for (auto t : lane)
                if (t != 0.0)
                {
                    CHOC_FAIL ("A lane is " + describeFrame (t) + " after reset()");
                    break;
                }
        }

        {
            // a seed placed before reset() is forgotten: the knob set afterwards is not moved
            auto performer = probe.engine.createPerformer();
            performer.clearTangents();
            performer.seedTangent (0, probe.knob, 1.0);
            performer.reset();
            probe.set (performer, 0.5);
            probe.block (performer, false);

            std::vector<double> lane;
            const auto output = probe.block (performer, true, std::addressof (lane));

            if (! allFramesHaveTheBitsOf (output, 0.5f))
                CHOC_FAIL ("A seed placed before reset() moved the knob to " + describeFrame (output.back()));

            if (lane.back() != 0.0)
                CHOC_FAIL ("A seed placed before reset() is still in its lane: " + describeFrame (lane.back()));
        }
    }

    {
        // A KNOWN LIMIT, pinned (not the behaviour anyone wants). An event
        // handler the host calls with addInputEvent() runs on the program alone:
        // the lanes are not told. Here `level` is a leaky sum of the knob, its
        // lane has grown to 10, and the host's setLevel (0) overwrites `level`
        // with a constant. The true derivative restarts from 0 (1 on the next
        // frame); the lane carries on from its stale 10 (10 on the next frame).
        // The same event arriving from *inside* the program (a value-to-event
        // shim, another node) is differentiated with everything else and is
        // right. Until the handlers themselves are differentiated, a host that
        // sends an event which rewrites state mid-window has to treat the lanes
        // of that state as stale (send such events before clearTangents() and
        // the seeds, as a shadow trainer does when it restores a snapshot).
        // If this test fails because the lane reads 1, the limit has been
        // lifted: change the pin and the paragraph in docs/features/Tangent-Lanes.md.
        CHOC_TEST (HostEventLeavesTheLanesStale_KnownLimit)

        KnobProbe probe (false, "; input event float32 setLevel",
                         "level = level * 0.9f + knob; out <- float64 (level);",
                         "float32 level; event setLevel (float32 v) { level = v; }");

        if (! probe.ok)
        {
            CHOC_FAIL ("Failed to build the probe: " + probe.messages.toString());
            return;
        }

        auto performer = probe.engine.createPerformer();
        probe.set (performer, 1.0);
        performer.clearTangents();
        performer.seedTangent (0, probe.knob, 1.0);
        std::vector<double> lane;

        for (int b = 0; b < 20; ++b)
            probe.block (performer, true, std::addressof (lane));

        CHOC_EXPECT_NEAR (lane.back(), 10.0, 1.0e-3);

        performer.addInputEvent (probe.event, 0, 0.0f);
        const auto output = probe.block (performer, true, std::addressof (lane));
        CHOC_EXPECT_NEAR (output.front(), 1.0, 1.0e-6);    // the program took the event
        CHOC_EXPECT_NEAR (lane.front(), 10.0, 1.0e-3);     // the lane did not (true value: 1)

        // what a host can do about it today: clear and re-seed after the event
        performer.addInputEvent (probe.event, 0, 0.0f);
        performer.clearTangents();
        performer.seedTangent (0, probe.knob, 1.0);
        probe.block (performer, true, std::addressof (lane));
        CHOC_EXPECT_NEAR (lane.front(), 1.0, 1.0e-6);
    }
}

//==============================================================================
/// The optimisation pipeline of a *plain* build. The tangent work split the
/// pipeline in two (a simplification before differentiation, with the
/// vectorisers and the unroller off, and the usual one after) and for a
/// morning the "off" switch was wired to fast maths: every plain build below
/// -O4 lost loop vectorisation and unrolling (3.4x the CPU on a 1024-element
/// loop at -O3). This asks for the optimised IR of such a loop at each level
/// and looks for vector arithmetic, which does not depend on a clock.
inline void runPipelineTests (choc::test::TestProgress& progress)
{
    static constexpr const char* loopSource = R"(
        processor LV [[ main ]]
        {
            output stream float out;

            float[1024] a, b;
            int n;

            void main()
            {
                for (wrap<1024> i)
                    b[i] = float (i) * 0.001f;

                loop
                {
                    let g = float (n & 255) * 0.0001f;

                    for (wrap<1024> i)
                        a[i] = a[i] * 0.999f + b[i] * g;

                    out <- a[7] + a[1000];
                    ++n;
                    advance();
                }
            }
        }
    )";

    for (int optimisationLevel : { -1, 1, 2, 3, 4, 0 })
    {
        choc::test::ScopedTest test (progress, "PlainBuildVectorisesLoops"
                                                 + (optimisationLevel < 0 ? std::string() : "_O" + std::to_string (optimisationLevel)));

        auto engine = cmaj::Engine::create();
        cmaj::DiagnosticMessageList messages;
        cmaj::Program program;

        engine.setBuildSettings (cmaj::BuildSettings().setFrequency (48000.0).setMaxBlockSize (64)
                                                      .setOptimisationLevel (optimisationLevel));

        if (! program.parse (messages, "Test.cmajor", loopSource) || ! engine.load (messages, program, {}, {}))
        {
            CHOC_FAIL ("Failed to load the loop program: " + messages.toString());
            continue;
        }

        const auto ir = engine.generateCode ("llvm", R"({ "targetFormat": "ir" })").generatedCode;

        if (ir.find ("define ") == std::string::npos)
        {
            CHOC_FAIL ("The llvm target did not return IR for targetFormat \"ir\"");
            continue;
        }

        // `fmul <4 x float>` and the like: arithmetic on a vector of floats
        size_t vectorOperations = 0;

        for (auto* op : { "fmul", "fadd" })
            for (auto pos = ir.find (std::string (op) + " "); pos != std::string::npos; pos = ir.find (std::string (op) + " ", pos + 1))
            {
                const auto endOfLine = ir.find ('\n', pos);
                const auto line = ir.substr (pos, endOfLine - pos);

                if (line.find (" x float>") != std::string::npos)
                    ++vectorOperations;
            }

        if (optimisationLevel == 0)
        {
            // (the unoptimised build has none: the test can tell the difference)
            CHOC_EXPECT_EQ (vectorOperations, (size_t) 0);
        }
        else if (vectorOperations == 0)
        {
            CHOC_FAIL ("The loop was not vectorised: no vector float arithmetic in the optimised IR");
        }
    }
}

inline void runUnitTests (choc::test::TestProgress& progress)
{
    CHOC_CATEGORY (Tangents);

    {
        CHOC_TEST (ProgramWithoutTangentsReportsZeroWidth)

        LinkedProgram gain (gainSource, "gain", 16, 0);

        if (! gain.ok)
        {
            CHOC_FAIL ("Failed to build the gain program: " + gain.messages.toString());
            return;
        }

        auto performer = gain.engine.createPerformer();
        CHOC_EXPECT_EQ (performer.getTangentWidth(), 0u);
        CHOC_EXPECT_TRUE (performer.seedTangent (0, gain.paramHandle, 1.0) != cmaj::Result::Ok);
        CHOC_EXPECT_TRUE (performer.advanceWithTangents() != cmaj::Result::Ok);
    }

    {
        // A vector written and read with a computed (non-constant) index. The
        // Groove Mixer's learned matrix (`float<25>`, `v.at (o * 5 + i)`) is
        // the first such program to be differentiated; before the Enzyme patch
        // (GLIA-PATCHES.md, 2) its type analysis asserted on the extractelement's
        // index operand and took the host process down (2026-10-16).
        CHOC_TEST (ComputedVectorIndexDifferentiates)

        LinkedProgram dynvec (dynamicIndexSource, "gain", 16, 1);

        if (! dynvec.ok)
        {
            CHOC_FAIL ("Failed to build the computed-index program with tangents: " + dynvec.messages.toString());
            return;
        }

        auto performer = dynvec.engine.createPerformer();
        CHOC_EXPECT_EQ (performer.getTangentWidth(), 1u);

        const uint32_t numFrames = 8;
        std::vector<float> input { 1, 2, 3, 4, 5, 6, 7, 8 };
        std::vector<float> output (numFrames), tangent (numFrames);

        CHOC_EXPECT_EQ ((int) performer.clearTangents(), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) performer.seedTangent (0, dynvec.paramHandle, 1.0), (int) cmaj::Result::Ok);

        performer.setBlockSize (numFrames);
        performer.setInputValue (dynvec.paramHandle, 0.5f, 0);
        performer.setInputFrames (dynvec.inHandle, input.data(), numFrames);
        CHOC_EXPECT_EQ ((int) performer.advanceWithTangents(), (int) cmaj::Result::Ok);
        performer.copyOutputFrames (dynvec.outHandle, output.data(), numFrames);
        CHOC_EXPECT_EQ ((int) performer.copyTangentOutputFrames (0, dynvec.outHandle, tangent.data(), numFrames), (int) cmaj::Result::Ok);

        for (uint32_t i = 0; i < numFrames; ++i)
        {
            CHOC_EXPECT_NEAR (output[i], input[i] * 0.5f, 1.0e-6f);   // out = the element just written = in * gain
            CHOC_EXPECT_NEAR (tangent[i], input[i], 1.0e-6f);         // d(out)/d(gain) = in
        }
    }

    {
        // A vector *register* read at a computed index. Upstream Enzyme's
        // type analysis treated the vector value as a pointer (TypeTree::Lookup)
        // and asserted on its `{[-1]:Float}` tree; Glia's AudioInput node hit it
        // as soon as a session was differentiated (GLIA-PATCHES.md, 3,
        // 2026-10-16). Builds without assertions skip the abort, so this only
        // fails red where Enzyme is compiled without NDEBUG (the plug-in's
        // Debug build); it still pins the derivative everywhere.
        CHOC_TEST (RegisterVectorComputedIndexDifferentiates)

        for (uint32_t lanes : { 1u, 8u })
        {
            LinkedProgram picked (registerVectorPairSource, "gain", 16, lanes);

            if (! picked.ok)
            {
                CHOC_FAIL ("Failed to build the register-vector program with tangents: " + picked.messages.toString());
                return;
            }

            auto performer = picked.engine.createPerformer();
            CHOC_EXPECT_EQ (performer.getTangentWidth(), lanes);

            const uint32_t numFrames = 4;
            std::vector<float> input;   // frame f, channel c = 10 * f + c

            for (uint32_t f = 0; f < numFrames; ++f)
                for (uint32_t c = 0; c < 4; ++c)
                    input.push_back ((float) (10 * f + c));

            std::vector<float> output (numFrames), tangent (numFrames);

            CHOC_EXPECT_EQ ((int) performer.clearTangents(), (int) cmaj::Result::Ok);
            CHOC_EXPECT_EQ ((int) performer.seedTangent (0, picked.paramHandle, 1.0), (int) cmaj::Result::Ok);

            performer.setBlockSize (numFrames);
            performer.setInputValue (picked.paramHandle, 0.5f, 0);
            performer.setInputFrames (picked.inHandle, input.data(), numFrames);
            CHOC_EXPECT_EQ ((int) performer.advanceWithTangents(), (int) cmaj::Result::Ok);
            performer.copyOutputFrames (picked.outHandle, output.data(), numFrames);
            CHOC_EXPECT_EQ ((int) performer.copyTangentOutputFrames (0, picked.outHandle, tangent.data(), numFrames), (int) cmaj::Result::Ok);

            for (uint32_t f = 0; f < numFrames; ++f)
            {
                // `pair` is left at 0 (channels 0 and 1): it is still a run-time
                // value, so the index is just as unknown to the compiler.
                const auto first = (float) (10 * f);
                CHOC_EXPECT_NEAR (output[f], first * 0.5f, 1.0e-6f);    // out = in[0] * gain
                CHOC_EXPECT_NEAR (tangent[f], first, 1.0e-6f);          // d(out)/d(gain) = in[0]
            }
        }
    }

    {
        CHOC_TEST (GainTangentIsTheInput)

        LinkedProgram gain (gainSource, "gain", 16, 2);

        if (! gain.ok)
        {
            CHOC_FAIL ("Failed to build the gain program with tangents: " + gain.messages.toString());
            return;
        }

        auto performer = gain.engine.createPerformer();
        CHOC_EXPECT_EQ (performer.getTangentWidth(), 2u);

        const uint32_t numFrames = 8;
        std::vector<float> input { 1, 2, 3, 4, 5, 6, 7, 8 };
        std::vector<float> output (numFrames), tangent0 (numFrames), tangent1 (numFrames);

        CHOC_EXPECT_EQ ((int) performer.clearTangents(), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) performer.seedTangent (0, gain.paramHandle, 1.0), (int) cmaj::Result::Ok);

        performer.setBlockSize (numFrames);
        performer.setInputValue (gain.paramHandle, 0.5f, 0);
        performer.setInputFrames (gain.inHandle, input.data(), numFrames);
        CHOC_EXPECT_EQ ((int) performer.advanceWithTangents(), (int) cmaj::Result::Ok);
        performer.copyOutputFrames (gain.outHandle, output.data(), numFrames);
        CHOC_EXPECT_EQ ((int) performer.copyTangentOutputFrames (0, gain.outHandle, tangent0.data(), numFrames), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) performer.copyTangentOutputFrames (1, gain.outHandle, tangent1.data(), numFrames), (int) cmaj::Result::Ok);

        for (uint32_t i = 0; i < numFrames; ++i)
        {
            CHOC_EXPECT_NEAR (output[i], input[i] * 0.5f, 1.0e-6f);   // the program itself is unchanged
            CHOC_EXPECT_NEAR (tangent0[i], input[i], 1.0e-6f);        // d(out)/d(gain) = in
            CHOC_EXPECT_NEAR (tangent1[i], 0.0f, 1.0e-6f);            // an unseeded lane stays zero
        }

        // Out-of-range lanes are rejected, and an unknown handle too.
        CHOC_EXPECT_TRUE (performer.seedTangent (2, gain.paramHandle, 1.0) != cmaj::Result::Ok);
        CHOC_EXPECT_TRUE (performer.copyTangentOutputFrames (2, gain.outHandle, tangent0.data(), numFrames) != cmaj::Result::Ok);
        CHOC_EXPECT_TRUE (performer.seedTangent (0, gain.inHandle, 1.0) != cmaj::Result::Ok);
    }

    {
        CHOC_TEST (GraphLevelValueSeedReachesTheNode)

        LinkedProgram graph (graphGainSource, "gain", 16, 2);

        if (! graph.ok)
        {
            CHOC_FAIL ("Failed to build the graph program with tangents: " + graph.messages.toString());
            return;
        }

        auto performer = graph.engine.createPerformer();
        const uint32_t numFrames = 8;
        std::vector<float> input { 1, 2, 3, 4, 5, 6, 7, 8 };
        std::vector<float> output (numFrames), tangent (numFrames);

        CHOC_EXPECT_EQ ((int) performer.clearTangents(), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) performer.seedTangent (0, graph.paramHandle, 1.0), (int) cmaj::Result::Ok);

        // two blocks: the seed must survive the ramp bookkeeping of the first
        for (int block = 0; block < 2; ++block)
        {
            performer.setBlockSize (numFrames);
            performer.setInputValue (graph.paramHandle, 0.5f, 0);
            performer.setInputFrames (graph.inHandle, input.data(), numFrames);
            CHOC_EXPECT_EQ ((int) performer.advanceWithTangents(), (int) cmaj::Result::Ok);
            performer.copyOutputFrames (graph.outHandle, output.data(), numFrames);
            performer.copyTangentOutputFrames (0, graph.outHandle, tangent.data(), numFrames);
        }

        for (uint32_t i = 0; i < numFrames; ++i)
        {
            CHOC_EXPECT_NEAR (output[i], input[i] * 0.5f, 1.0e-6f);
            CHOC_EXPECT_NEAR (tangent[i], input[i], 1.0e-6f);   // d(out)/d(gain) = in, through the graph
        }
    }

    {
        CHOC_TEST (SmootherTangentFollowsFiniteDifference)

        const uint32_t blockSize = 16, numFrames = 64;
        LinkedProgram smoother (smootherSource, "coeff", blockSize, 1);

        if (! smoother.ok)
        {
            CHOC_FAIL ("Failed to build the smoother program with tangents: " + smoother.messages.toString());
            return;
        }

        const double coeff = 0.1, h = 1.0e-4;
        LinkedProgram plain (smootherSource, "coeff", blockSize, 0);
        auto above = renderPlain (plain, coeff + h, 1.0f, numFrames, blockSize);
        auto below = renderPlain (plain, coeff - h, 1.0f, numFrames, blockSize);

        auto performer = smoother.engine.createPerformer();
        CHOC_EXPECT_EQ ((int) performer.clearTangents(), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) performer.seedTangent (0, smoother.paramHandle, 1.0), (int) cmaj::Result::Ok);

        std::vector<float> input (blockSize, 1.0f), output (blockSize), tangent (blockSize);
        double maxError = 0, maxTangent = 0;

        for (uint32_t done = 0; done < numFrames; done += blockSize)
        {
            performer.setBlockSize (blockSize);
            performer.setInputValue (smoother.paramHandle, coeff, 0);
            performer.setInputFrames (smoother.inHandle, input.data(), blockSize);
            CHOC_EXPECT_EQ ((int) performer.advanceWithTangents(), (int) cmaj::Result::Ok);
            performer.copyOutputFrames (smoother.outHandle, output.data(), blockSize);
            performer.copyTangentOutputFrames (0, smoother.outHandle, tangent.data(), blockSize);

            for (uint32_t i = 0; i < blockSize; ++i)
            {
                auto frame = done + i;
                auto finiteDifference = (double (above[frame]) - double (below[frame])) / (2.0 * h);
                maxError = std::max (maxError, std::abs (double (tangent[i]) - finiteDifference));
                maxTangent = std::max (maxTangent, std::abs (finiteDifference));
            }
        }

        // d(y_n)/d(coeff) for a unit step is n (1-c)^(n-1): a few units; float32
        // output and the finite-difference step put the agreement at ~1e-3.
        CHOC_EXPECT_TRUE (maxTangent > 1.0);
        CHOC_EXPECT_TRUE (maxError < 2.0e-3 * maxTangent);
    }

    {
        CHOC_TEST (DelayLineCarriesTangentAcrossFrames)

        const uint32_t blockSize = 16, numBlocks = 6;
        LinkedProgram delayed (delaySource, "gain", blockSize, 1);

        if (! delayed.ok)
        {
            CHOC_FAIL ("Failed to build the delay program with tangents: " + delayed.messages.toString());
            return;
        }

        auto performer = delayed.engine.createPerformer();
        CHOC_EXPECT_EQ ((int) performer.clearTangents(), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) performer.seedTangent (0, delayed.paramHandle, 1.0), (int) cmaj::Result::Ok);

        std::vector<float> history, output (blockSize), tangent (blockSize);
        int checked = 0;

        for (uint32_t b = 0; b < numBlocks; ++b)
        {
            std::vector<float> input (blockSize);

            for (uint32_t i = 0; i < blockSize; ++i)
                input[i] = 0.25f * float ((b * blockSize + i) % 7) - 0.5f;   // a non-repeating, non-zero pattern

            history.insert (history.end(), input.begin(), input.end());

            performer.setBlockSize (blockSize);
            performer.setInputValue (delayed.paramHandle, 0.5f, 0);
            performer.setInputFrames (delayed.inHandle, input.data(), blockSize);
            CHOC_EXPECT_EQ ((int) performer.advanceWithTangents(), (int) cmaj::Result::Ok);
            performer.copyOutputFrames (delayed.outHandle, output.data(), blockSize);
            performer.copyTangentOutputFrames (0, delayed.outHandle, tangent.data(), blockSize);

            for (uint32_t i = 0; i < blockSize; ++i)
            {
                const auto frame = b * blockSize + i;

                if (frame < 64)
                {
                    CHOC_EXPECT_NEAR (output[i], 0.0f, 1.0e-6f);
                    CHOC_EXPECT_NEAR (tangent[i], 0.0f, 1.0e-6f);
                }
                else
                {
                    const auto delayedInput = history[frame - 64];
                    CHOC_EXPECT_NEAR (output[i], 0.5f * delayedInput, 1.0e-6f);   // the signal, 64 frames late
                    CHOC_EXPECT_NEAR (tangent[i], delayedInput, 1.0e-6f);         // d(out)/d(gain) = in, 64 frames late
                    ++checked;
                }
            }
        }

        CHOC_EXPECT_TRUE (checked >= 32);
    }

    {
        CHOC_TEST (PlainSnapshotRestoresIntoTangentBuild)

        // The shadow trainer restores a snapshot of the live program (built
        // without lanes) into its own build of the same program with lanes:
        // the state block must have the same layout and the program must
        // continue from it exactly.
        const uint32_t blockSize = 16;
        LinkedProgram plain (smootherSource, "coeff", blockSize, 0);
        LinkedProgram withLanes (smootherSource, "coeff", blockSize, 4);

        if (! plain.ok || ! withLanes.ok)
        {
            CHOC_FAIL ("Failed to build the smoother programs: " + plain.messages.toString() + withLanes.messages.toString());
            return;
        }

        auto live = plain.engine.createPerformer();
        auto shadow = withLanes.engine.createPerformer();
        CHOC_EXPECT_EQ (live.getStateSize(), shadow.getStateSize());

        std::vector<float> input (blockSize, 1.0f), liveOut (blockSize), shadowOut (blockSize);

        auto runBlock = [&] (cmaj::Performer& p, cmaj::EndpointHandle param, cmaj::EndpointHandle in, cmaj::EndpointHandle out, std::vector<float>& dest)
        {
            p.setBlockSize (blockSize);
            p.setInputValue (param, 0.2, 0);
            p.setInputFrames (in, input.data(), blockSize);
            p.advance();
            p.copyOutputFrames (out, dest.data(), blockSize);
        };

        for (int i = 0; i < 3; ++i)
            runBlock (live, plain.paramHandle, plain.inHandle, plain.outHandle, liveOut);

        CHOC_EXPECT_TRUE (shadow.restoreState (live.getState()));

        runBlock (live, plain.paramHandle, plain.inHandle, plain.outHandle, liveOut);
        runBlock (shadow, withLanes.paramHandle, withLanes.inHandle, withLanes.outHandle, shadowOut);

        for (uint32_t f = 0; f < blockSize; ++f)
            CHOC_EXPECT_NEAR (shadowOut[f], liveOut[f], 1.0e-6f);
    }

    {
        CHOC_TEST (ShadowFlowOnTheHostTestCell)

        // Exactly what GradientTrainer does: a plain build drives the program
        // (bias 1, a few blocks), its state is snapshotted and restored into an
        // 8-lane -O4 build, lane 0 is seeded on cell_bias, and one 512-frame
        // block is advanced with tangents. The membrane must sound (the
        // restored bias is in effect) and its tangent must be 60 on the pulse.
        const uint32_t blockSize = 512;

        auto build = [] (uint32_t width, cmaj::DiagnosticMessageList& messages, cmaj::Engine& engine,
                         cmaj::EndpointHandle& bias, cmaj::EndpointHandle& in, cmaj::EndpointHandle& vm, cmaj::EndpointHandle& audioOut)
        {
            engine = cmaj::Engine::create();
            cmaj::Program program;

            if (! program.parse (messages, "Test.cmajor", cellSource))
                return false;

            engine.setBuildSettings (cmaj::BuildSettings().setFrequency (48000.0).setMaxBlockSize (512)
                                                          .setOptimisationLevel (4).setTangentWidth (width));

            if (! engine.load (messages, program, {}, {}))
                return false;

            // every endpoint, as the plug-in's AudioMIDIPerformer requests them
            for (auto& e : engine.getInputEndpoints())
                engine.getEndpointHandle (e.endpointID.toString().c_str());

            for (auto& e : engine.getOutputEndpoints())
                engine.getEndpointHandle (e.endpointID.toString().c_str());

            bias = engine.getEndpointHandle ("cell_bias");
            in = engine.getEndpointHandle ("stream_input_0");
            vm = engine.getEndpointHandle ("cell_vmOut");
            audioOut = engine.getEndpointHandle ("stream_output_0");
            return engine.link (messages, {});
        };

        cmaj::DiagnosticMessageList messages;
        cmaj::Engine plainEngine, laneEngine;
        cmaj::EndpointHandle plainBias, plainIn, plainVm, plainOut, laneBias, laneIn, laneVm, laneOut;

        if (! build (0, messages, plainEngine, plainBias, plainIn, plainVm, plainOut)
             || ! build (8, messages, laneEngine, laneBias, laneIn, laneVm, laneOut))
        {
            CHOC_FAIL ("Failed to build the cell programs: " + messages.toString());
            return;
        }

        auto live = plainEngine.createPerformer();
        auto shadow = laneEngine.createPerformer();
        CHOC_EXPECT_EQ (live.getStateSize(), shadow.getStateSize());

        std::vector<float> silence ((size_t) blockSize * 12, 0.0f), audio ((size_t) blockSize * 12);
        std::vector<double> vm (blockSize), tangent (blockSize);

        auto drive = [&] (cmaj::Performer& p, cmaj::EndpointHandle in, cmaj::EndpointHandle out, bool withTangents)
        {
            p.setBlockSize (blockSize);
            p.setInputFrames (in, silence.data(), blockSize);

            if (withTangents)
            {
                CHOC_EXPECT_EQ ((int) p.advanceWithTangents(), (int) cmaj::Result::Ok);
            }
            else
            {
                p.advance();
            }

            p.copyOutputFrames (out, audio.data(), blockSize);
        };

        live.setInputValue (plainBias, 1.0f, 0);

        for (int b = 0; b < 3; ++b)
        {
            drive (live, plainIn, plainOut, false);
            live.copyOutputFrames (plainVm, vm.data(), blockSize);
        }

        CHOC_EXPECT_NEAR (audio[0], 1.0f, 1.0e-6f);   // the live program carries bias 1

        auto snapshot = live.getState();
        CHOC_EXPECT_TRUE (shadow.restoreState (snapshot));
        CHOC_EXPECT_EQ ((int) shadow.clearTangents(), (int) cmaj::Result::Ok);
        CHOC_EXPECT_EQ ((int) shadow.seedTangent (0, laneBias, 1.0), (int) cmaj::Result::Ok);

        drive (shadow, laneIn, laneOut, true);
        shadow.copyOutputFrames (laneVm, vm.data(), blockSize);
        shadow.copyTangentOutputFrames (0, laneVm, tangent.data(), blockSize);

        double maxVm = 0, maxTangent = 0;

        for (uint32_t f = 0; f < blockSize; ++f)
        {
            maxVm = std::max (maxVm, vm[f]);
            maxTangent = std::max (maxTangent, tangent[f]);
        }

        CHOC_EXPECT_NEAR (audio[0], 1.0f, 1.0e-6f);    // the restored bias is in effect in the shadow
        // the membrane sounds: 60 x bias, with the seeded bias one float32 step
        // from the restored 1.0 (see runWarmCacheTests)
        CHOC_EXPECT_NEAR (maxVm, 60.0, 60.0 * 1.2e-7);
        CHOC_EXPECT_NEAR (maxTangent, 60.0, 1.0e-6);   // d(vm)/d(bias) on the pulse
    }

    runSeedingTests (progress);
    runSeedEdgeTests (progress);
    runFiniteDifferenceTests (progress);
    runWarmCacheTests (progress);
    runLinkWidthTests (progress);
    runPipelineTests (progress);
    runBenchmarkIfRequested (progress);
}

} // namespace cmaj::tangent_tests
