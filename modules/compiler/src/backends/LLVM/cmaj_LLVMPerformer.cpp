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

#include "../../../include/cmaj_DefaultFlags.h"

#if CMAJ_ENABLE_PERFORMER_LLVM || CMAJ_ENABLE_CODEGEN_LLVM_WASM

#include "../../../include/cmaj_ErrorHandling.h"
#include "../../../../../include/cmajor/COM/cmaj_EngineFactoryInterface.h"

#include "cmaj_LLVM.h"

#ifndef CMAJ_LLVM_RUN_VERIFIER
 #define CMAJ_LLVM_RUN_VERIFIER 0
#endif

#undef DEBUG
#define LLVM_DISABLE_ABI_BREAKING_CHECKS_ENFORCING 1

#include "choc/platform/choc_DisableAllWarnings.h"

#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IRPrintingPasses.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/ExecutionEngine/ExecutionEngine.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/RTDyldObjectLinkingLayer.h"
#include "llvm/ExecutionEngine/RTDyldMemoryManager.h"
#include "llvm/ExecutionEngine/SectionMemoryManager.h"
#include "llvm/Support/Process.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar.h"
#include "llvm/Transforms/Scalar/GVN.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Transforms/Utils/SplitModule.h"

#include "choc/platform/choc_ReenableAllWarnings.h"
#include "choc/memory/choc_AlignedMemoryBlock.h"
#include "choc/text/choc_Files.h"
#include "choc/text/choc_OpenSourceLicenseList.h"

#include "../../codegen/cmaj_CodeGenerator.h"
#include "../cmaj_EngineBase.h"

#include "cmaj_LLVMGenerator.h"

namespace cmaj::llvm
{

static void initialiseLLVM()
{
    struct LLVMInit
    {
        LLVMInit()
        {
            LLVMInitializeAllTargetInfos();
            LLVMInitializeAllTargets();
            LLVMInitializeAllTargetMCs();
            LLVMInitializeAllAsmPrinters();
        }
    };

    static LLVMInit initialiser;
}

#if CMAJ_ENABLE_PERFORMER_LLVM

#ifdef __APPLE__
//==============================================================================
// A minimal in-process ExecutorProcessControl that provides dylib management
// without using SelfExecutorProcessControl's UnwindInfoManager. This is required
// for MacOS to avoid issues if large numbers of libraries are registered in the
// same process
class SafeInProcessEPC  : public ::llvm::orc::ExecutorProcessControl
{
public:
    SafeInProcessEPC (::llvm::Triple targetTriple)
        : ExecutorProcessControl (std::make_shared<::llvm::orc::SymbolStringPool>(),
                                  std::make_unique<::llvm::orc::InPlaceTaskDispatcher>())
    {
        this->TargetTriple            = std::move (targetTriple);
        this->PageSize                = static_cast<unsigned> (::llvm::sys::Process::getPageSizeEstimate());
        this->DylibMgr                = &dyLibManager;
        this->JDI.JITDispatchFunction = ::llvm::orc::ExecutorAddr::fromPtr (&jitDispatchViaWrapperFunctionManager);
        this->JDI.JITDispatchContext  = ::llvm::orc::ExecutorAddr::fromPtr (this);
    }

    ::llvm::Expected<int32_t> runAsMain (::llvm::orc::ExecutorAddr mainAddr, ::llvm::ArrayRef<std::string> args) override
    {
        return mainAddr.toPtr<int(*)(int, char *[])>()(static_cast<int> (args.size()), nullptr);
    }

    ::llvm::Expected<int32_t> runAsVoidFunction (::llvm::orc::ExecutorAddr addr) override
    {
        return addr.toPtr<int(*)()>()();
    }

    ::llvm::Expected<int32_t> runAsIntFunction (::llvm::orc::ExecutorAddr addr, int arg) override
    {
        return addr.toPtr<int(*)(int)>()(arg);
    }

    void callWrapperAsync (::llvm::orc::ExecutorAddr wrapperAddr, IncomingWFRHandler handler, ::llvm::ArrayRef<char> argBuffer) override
    {
        using WrapperFnTy = ::llvm::orc::shared::CWrapperFunctionResult(*)(const char *, size_t);
        auto *fn = wrapperAddr.toPtr<WrapperFnTy>();
        handler (fn (argBuffer.data(), argBuffer.size()));
    }

    ::llvm::Error disconnect() override { return ::llvm::Error::success(); }

    class DylibManager : public ::llvm::orc::DylibManager
    {
        ::llvm::Expected<::llvm::orc::tpctypes::DylibHandle> loadDylib (const char* path) override
        {
            std::string errMsg;
            auto dylib = ::llvm::sys::DynamicLibrary::getPermanentLibrary (path, &errMsg);

            if (! dylib.isValid())
                return ::llvm::make_error<::llvm::StringError> (std::move (errMsg), ::llvm::inconvertibleErrorCode());

            return ::llvm::orc::ExecutorAddr::fromPtr (dylib.getOSSpecificHandle());
        }

        void lookupSymbolsAsync (::llvm::ArrayRef<::llvm::orc::DylibManager::LookupRequest> request, ::llvm::orc::DylibManager::SymbolLookupCompleteFn complete) override
        {
            std::vector<::llvm::orc::tpctypes::LookupResult> results;

            for (const auto& req : request)
            {
                ::llvm::orc::tpctypes::LookupResult result;

                for (const auto& kvp : req.Symbols)
                {
                    auto name = (*kvp.first).str();
                    auto addr = ::llvm::sys::DynamicLibrary::SearchForAddressOfSymbol (name);

                    if (! addr && kvp.second == ::llvm::orc::SymbolLookupFlags::RequiredSymbol)
                    {
                        complete (::llvm::make_error<::llvm::StringError> ("Symbol not found: " + name, ::llvm::inconvertibleErrorCode()));
                        return;
                    }

                    result.push_back (::llvm::orc::ExecutorSymbolDef (::llvm::orc::ExecutorAddr::fromPtr (addr), ::llvm::JITSymbolFlags::Exported));
                }

                results.push_back (std::move (result));
            }

            complete (std::move (results));
        }
    };

private:
    DylibManager dyLibManager;

    static ::llvm::orc::shared::CWrapperFunctionResult jitDispatchViaWrapperFunctionManager (void*, const void*, const char*, size_t)
    {
        return ::llvm::orc::shared::CWrapperFunctionResult();
    }

};
#endif

//==============================================================================
struct LLJITHolder
{
    LLJITHolder (int optimisationLevel)
    {
        ::llvm::sys::DynamicLibrary::LoadLibraryPermanently (nullptr);

        if (auto machineBuilder = ::llvm::orc::JITTargetMachineBuilder::detectHost())
        {
            auto targetTriple = machineBuilder->getTargetTriple();
            auto& opts = machineBuilder->getOptions();
            opts.ExceptionModel = ::llvm::ExceptionHandling::None;
            opts.setFPDenormalMode (::llvm::DenormalMode::getPositiveZero());
            opts.setFP32DenormalMode (::llvm::DenormalMode::getPositiveZero());

            // Mirror the IR-level fast-maths flags (BuildSettings::shouldUseFastMaths,
            // i.e. optimisation level 4 and above) in the target machine, so the
            // back-end may contract and re-associate FP operations when lowering.
            if (optimisationLevel >= 4)
            {
                opts.UnsafeFPMath = true;
                opts.NoInfsFPMath = true;
                opts.NoNaNsFPMath = true;
                opts.NoTrappingFPMath = true;
            }

            machineBuilder->setCodeGenOptLevel (getCodeGenOptLevel (optimisationLevel));

            ::llvm::orc::LLJITBuilder builder;
            builder.setJITTargetMachineBuilder (machineBuilder.get());

           #ifdef __APPLE__
            // Workaround an issue where registering multiple JIT instances in shared libraries
            // in the same process causes a jit failure
            if (targetTriple.isOSBinFormatMachO())
            {
                builder.setExecutorProcessControl (std::make_unique<SafeInProcessEPC> (targetTriple));

                builder.setObjectLinkingLayerCreator ([] (::llvm::orc::ExecutionSession& ES, const ::llvm::Triple&) -> ::llvm::Expected<std::unique_ptr<::llvm::orc::ObjectLayer>>
                {
                    return std::make_unique<::llvm::orc::RTDyldObjectLinkingLayer> (ES, [] { return std::make_unique<::llvm::SectionMemoryManager>(); });
                });
            }
           #endif

            if (auto jit = builder.create())
            {
                if (auto e = jit.takeError())
                    throwError (Errors::failedToJit (toString (std::move (e))));

                lljit = std::move (*jit);

                if (auto gen = ::llvm::orc::DynamicLibrarySearchGenerator
                                    ::GetForCurrentProcess (lljit->getDataLayout().getGlobalPrefix()))
                    lljit->getMainJITDylib().addGenerator (std::move (*gen));

                return;
            }
        }

        CMAJ_ASSERT_FALSE;
    }

    /// Adds an object file (one part of LLVMCodeGenerator::emitObjectCode) to
    /// the JIT. Objects added to the same JIT link against each other, and are
    /// linked lazily, on the first lookup.
    void addObjectFile (const std::string& objectCode)
    {
        auto buffer = ::llvm::MemoryBuffer::getMemBufferCopy ({ objectCode.data(), objectCode.size() }, "cmajor");

        if (auto err = lljit->addObjectFile (std::move (buffer)))
            throwError (Errors::failedToJit (toString (std::move (err))));
    }

    void initialise()
    {
        if (auto err = lljit->initialize (lljit->getMainJITDylib()))
            throwError (Errors::failedToJit (toString (std::move (err))));
    }

    void addExternalFunctionSymbols (const std::unordered_map<std::string, void*>& functionPointers)
    {
        auto& processSymbols = lljit->getMainJITDylib();

        for (auto& f : functionPointers)
        {
            auto mangledName = lljit->mangleAndIntern (f.first);
            auto pointer = ::llvm::JITEvaluatedSymbol::fromPointer (f.second);

          #if (LLVM_VERSION_MAJOR <= 15)
            if (processSymbols.define (::llvm::orc::absoluteSymbols ({{ mangledName, pointer }})))
            {
                // handle failure?
            }
          #else
            auto symbol = ::llvm::orc::ExecutorSymbolDef (::llvm::orc::ExecutorAddr (pointer.getAddress()), pointer.getFlags());

            if (processSymbols.define (::llvm::orc::absoluteSymbols ({{ mangledName, symbol }})))
            {
                // handle failure?
            }
          #endif
        }
    }

    void* findSymbol (std::string_view name)
    {
        if (auto result = lljit->lookup (std::string (name)))
            return reinterpret_cast<void*> (result.get().getValue());

        return nullptr;
    }

    std::string getTargetTriple() const         { return lljit->getTargetTriple().normalize(); }
    const ::llvm::DataLayout& getDataLayout()   { return lljit->getDataLayout(); }

private:
    std::unique_ptr<::llvm::orc::LLJIT> lljit;

    static ::llvm::CodeGenOptLevel getCodeGenOptLevel (int level)
    {
        switch (LLVMCodeGenerator::getOptimisationLevelWithDefault (level))
        {
            // NB: If we skip optimisation altogether, then some large array alloca operations
            // spew out millions of instructions and cause llvm to meltdown.. so if asked for -O0,
            // we'll actually do -O1, which seems to mitigate the troublesome examples we've found.
            case 0:    return ::llvm::CodeGenOptLevel::Less;
            case 1:    return ::llvm::CodeGenOptLevel::Less;
            case 2:    return ::llvm::CodeGenOptLevel::Default;
            case 3:    return ::llvm::CodeGenOptLevel::Aggressive;
            default:   return ::llvm::CodeGenOptLevel::Default;
        }
    }
};

//==============================================================================
//==============================================================================
struct LLVMEngine
{
    LLVMEngine (EngineBase<LLVMEngine>& e) : engine (e)
    {
        initialiseLLVM();
    }

    EngineBase<LLVMEngine>& engine;

    // Bumped whenever the cache entry layout changes (see LinkedCode::storeObjectsInCache)
    static std::string getEngineVersion()   { return "llvm2"; }

    /// `arch-vendor-os-cpu` of the process the JIT runs in (no OS version, so a
    /// system update does not discard the cache). A cache entry holds native
    /// object code built for the CPU it was compiled on, so the CPU is part of
    /// the name and its feature set part of the hash (getCacheTargetFeatures).
    /// See EngineBase::getCacheKey.
    static std::string getCacheTargetDescription()
    {
        const ::llvm::Triple triple { ::llvm::sys::getProcessTriple() };
        auto cpu = ::llvm::sys::getHostCPUName().str();

        if (cpu.empty())
            cpu = "generic";

        // The key's own separators are '-' and '_'
        for (auto& c : cpu)
            if (c == '-' || c == '_')
                c = '.';

        return triple.getArchName().str() + "-" + triple.getVendorName().str() + "-"
                 + std::string (::llvm::Triple::getOSTypeName (triple.getOS())) + "-" + cpu;
    }

    /// The host CPU's feature set, in a stable order, for the cache key's hash.
    static std::string getCacheTargetFeatures()
    {
        std::vector<std::string> features;

        for (auto& f : ::llvm::sys::getHostCPUFeatures())
            if (f.second)
                features.push_back (f.first().str());

        std::sort (features.begin(), features.end());
        return choc::text::joinStrings (features, ",");
    }

    /// How many threads native codegen may use: the engine option
    /// "codegenThreads" if given, else the number of cores, capped.
    unsigned getNumCodegenThreads() const
    {
        auto& options = engine.options;

        if (options.isObject() && options.hasObjectMember ("codegenThreads"))
            if (auto n = options["codegenThreads"].getWithDefault<int64_t> (0); n > 0)
                return static_cast<unsigned> (n);

        auto cores = std::thread::hardware_concurrency();
        return cores == 0 ? 1u : std::min (cores, 8u);
    }

    static constexpr bool canUseForwardBranches = true;
    static constexpr bool usesDynamicRateAndSessionID = false;
    static constexpr bool allowTopLevelSlices = false;
    static constexpr bool supportsExternalFunctions = true;
    static bool engineSupportsIntrinsic (AST::Intrinsic::Type) { return true; }

    using InitialiseFn       = void*(*)(void*, int32_t*, int32_t, double);
    using AdvanceOneFrameFn  = void(*)(void*, void*);
    using AdvanceBlockFn     = void(*)(void*, void*, uint32_t);
    using SetValueRampFn     = void(*)(void*, const void*, uint32_t);
    using AdvanceBlockWithTangentsFn    = void(*)(void*, void**, void*, void**, uint32_t);
    using AdvanceOneFrameWithTangentsFn = void(*)(void*, void**, void*, void**);

    //==============================================================================
    struct LinkedCode
    {
        LinkedCode (LLVMEngine& llvmEngine, bool isSingleFrameOnly, double latencyToUse,
                    CacheDatabaseInterface* cache, const char* cacheKey)
           : lljit (llvmEngine.engine.buildSettings.getOptimisationLevel()),
             latency (latencyToUse)
        {
            LLVMCodeGenerator codeGen (*llvmEngine.engine.program,
                                       llvmEngine.engine.options,
                                       llvmEngine.engine.buildSettings,
                                       lljit.getTargetTriple(),
                                       lljit.getDataLayout(),
                                       stringDictionary,
                                       false);

            codeGen.addNativeOverriddenFunctions (llvmEngine.engine.program->externalFunctionManager);

            // The link is reported in phases ("link/..."), so a host can show
            // where a slow load spent its time. A program that has been built
            // before on this machine comes back from the cache as native object
            // code and skips straight to the JIT link.
            auto& timings = llvmEngine.engine.compilePerformanceTimes;
            std::vector<std::string> objects;
            bool loadedFromCache = false;

            if (cache != nullptr)
            {
                auto pc = timings.getCounter ("link/cache");
                loadedFromCache = loadObjectsFromCache (*cache, cacheKey, stringDictionary, objects);
                timings.addNote (loadedFromCache ? "cache: hit (" + std::to_string (objects.size()) + " objects, "
                                                        + choc::text::getByteSizeDescription (getTotalSize (objects)) + ")"
                                                 : "cache: miss");
            }

            if (! loadedFromCache)
            {
                {
                    auto pc = timings.getCounter ("link/ir");

                    if (! codeGen.generateIR())
                        CMAJ_ASSERT_FALSE;
                }

                {
                    auto pc = timings.getCounter ("link/optimise");
                    codeGen.optimise();
                }

                {
                    auto pc = timings.getCounter ("link/codegen");
                    objects = codeGen.emitObjectCode (llvmEngine.getNumCodegenThreads());
                }

                if (objects.empty())
                    throwError (Errors::failedToLink ("Native code generation failed"));

                {
                    std::vector<std::string> sizes;

                    for (auto& o : objects)
                        sizes.push_back (choc::text::getByteSizeDescription (o.size()));

                    timings.addNote ("codegen: " + std::to_string (objects.size()) + " objects on "
                                       + std::to_string (llvmEngine.getNumCodegenThreads()) + " threads ("
                                       + choc::text::joinStrings (sizes, ", ") + ")");
                }

                // A program bound to native functions is not cached: the
                // pointers are only meaningful to this process.
                if (cache != nullptr && codeGen.externalFunctionPointers.empty())
                {
                    auto pc = timings.getCounter ("link/cache");
                    storeObjectsInCache (*cache, cacheKey, stringDictionary, objects);
                    timings.addNote ("cache: stored " + choc::text::getByteSizeDescription (getTotalSize (objects)));
                }
            }

            nativeTypeLayouts.createLayout = [&codeGen] (const AST::TypeBase& t) { return codeGen.createNativeTypeLayout (t); };

            stateSize = codeGen.getStateSize();
            ioSize = codeGen.getIOSize();

            auto alignmentBits = std::max (codeGen.getStateAlignment(), codeGen.getIOAlignment());

            if (alignmentBits > alignmentBytes * 8)
                throwError (Errors::failedToLink ("Memory alignment requirements not met"));

            initialiseEndpointHandlers (codeGen, llvmEngine.engine.endpointHandles);

            {
                auto pc = timings.getCounter ("link/jit");
                lljit.addExternalFunctionSymbols (codeGen.externalFunctionPointers);

                for (auto& o : objects)
                    lljit.addObjectFile (o);

                lljit.initialise();

                loadFunction (initialiseFn, LLVMCodeGenerator::getInitFunctionName());

                if (isSingleFrameOnly)
                    loadFunction (advanceOneFrameFn, LLVMCodeGenerator::getAdvanceOneFrameFunctionName());
                else
                    loadFunction (advanceBlockFn, LLVMCodeGenerator::getAdvanceBlockFunctionName());

                tangentWidth = llvmEngine.engine.buildSettings.getTangentWidth();

                if (tangentWidth > 0)
                {
                    if (isSingleFrameOnly)
                        loadFunction (advanceOneFrameWithTangentsFn, LLVMCodeGenerator::getAdvanceWithTangentsFunctionName());
                    else
                        loadFunction (advanceBlockWithTangentsFn, LLVMCodeGenerator::getAdvanceWithTangentsFunctionName());
                }

                for (auto& e : inputValues)
                    loadFunction (e.setValue, e.setValueFnName);
            }
        }

        //==============================================================================
        LLJITHolder lljit;
        choc::value::SimpleStringDictionary stringDictionary;
        NativeTypeLayoutCache nativeTypeLayouts;
        size_t stateSize = 0, ioSize = 0;
        static constexpr size_t alignmentBytes = 128;

        double latency;

        InitialiseFn        initialiseFn = {};
        AdvanceOneFrameFn   advanceOneFrameFn = {};
        AdvanceBlockFn      advanceBlockFn = {};

        // Tangent lanes (see LLVMCodeGenerator::createTangentFunction)
        uint32_t tangentWidth = 0;
        AdvanceBlockWithTangentsFn    advanceBlockWithTangentsFn = {};
        AdvanceOneFrameWithTangentsFn advanceOneFrameWithTangentsFn = {};

        //==============================================================================
        struct InputStreamEndpoint
        {
            EndpointHandle handle;
            size_t addressOffset = 0, frameSize = 0, frameStride = 0;
            ptr<const NativeTypeLayout> frameLayout;
        };

        struct InputValueEndpoint
        {
            EndpointHandle handle;
            size_t dataSize = 0;
            ptr<const NativeTypeLayout> layout;
            std::string setValueFnName;
            SetValueRampFn setValue = {};

            // Where the endpoint's current value sits in the state block, and its
            // scalar type, so a tangent lane can be seeded on it (see seedTangent).
            // canSeed is false when the value is not a float scalar.
            size_t stateOffset = 0;
            bool canSeed = false, isFloat64 = false;

            // Where the endpoint's ramp counter (frames still to go) and its
            // per-frame increment sit, when the value is one the program ramps:
            // delivering a seed must leave a ramp that moves the knob alone
            // (see JITInstance::deliverPendingSeeds).
            size_t rampFramesOffset = 0;
            bool hasRampFrames = false;
            size_t rampIncrementOffset = 0;

            // What the endpoint's annotation says about where the value may go,
            // which decides where delivering a seed may put it (see
            // JITInstance::getNeighbourForSeed): the declared range, whether the
            // value is one of a set of choices rather than a quantity (`discrete`,
            // `boolean` or a `text` list of options), and whether it moves in
            // whole-number steps.
            bool hasMinimum = false, hasMaximum = false;
            double minimum = 0, maximum = 0;
            bool isChoice = false, hasWholeNumberStep = false;

            void readRange (const choc::value::ValueView& annotation)
            {
                if (! annotation.isObject())
                    return;

                const auto readNumber = [&] (const char* name, double& result)
                {
                    if (! annotation.hasObjectMember (name))
                        return false;

                    auto v = annotation[name];

                    if (! (v.isInt() || v.isFloat()))
                        return false;

                    result = v.getWithDefault<double> (0);
                    return std::isfinite (result);
                };

                const auto isTrue = [&] (const char* name)
                {
                    return annotation.hasObjectMember (name) && annotation[name].isBool() && annotation[name].getBool();
                };

                hasMinimum = readNumber ("min", minimum);
                hasMaximum = readNumber ("max", maximum);
                isChoice = isTrue ("discrete") || isTrue ("boolean")
                            || (annotation.hasObjectMember ("text") && annotation["text"].isString());

                double step = 0;
                hasWholeNumberStep = readNumber ("step", step) && step >= 1.0 && step == std::floor (step);
            }
        };

        struct OutputStreamEndpoint
        {
            EndpointHandle handle;
            size_t addressOffset = 0, frameSize = 0, frameStride = 0;
            ptr<const NativeTypeLayout> frameLayout;
        };

        struct OutputValueEndpoint
        {
            EndpointHandle handle;
            size_t addressOffset = 0;
            ptr<const NativeTypeLayout> layout;
        };

        struct OutputEventEndpoint
        {
            EndpointHandle handle;
            size_t eventCountAddressOffset = 0, eventListStartAddressOffset = 0,
                   eventListElementStride = 0, typeFieldOffset = 0;

            struct EventTypeHandler
            {
                uint32_t offset = 0;
                ptr<const NativeTypeLayout> layout;
            };

            std::vector<EventTypeHandler> eventTypeHandlers;
        };

        std::vector<InputStreamEndpoint>  inputStreams;
        std::vector<InputValueEndpoint>   inputValues;
        std::vector<OutputStreamEndpoint> outputStreams;
        std::vector<OutputValueEndpoint>  outputValues;
        std::vector<OutputEventEndpoint>  outputEvents;

        //==============================================================================
        // A cache entry is the linked program's native object code, one object
        // per codegen part, with the string dictionary it was built with:
        //
        //   "CMJO", u32 version, u32 dictionary size, dictionary,
        //   u32 part count, then per part: u32 size, object file
        //
        // The key names the target and CPU (getCacheTargetDescription), so an
        // entry is only ever offered to the machine type that built it.
        static constexpr const char* cacheEntryMagic = "CMJO";
        static constexpr uint32_t cacheEntryVersion = 1;

        static size_t getTotalSize (const std::vector<std::string>& objects)
        {
            size_t total = 0;

            for (auto& o : objects)
                total += o.size();

            return total;
        }

        static void storeObjectsInCache (CacheDatabaseInterface& cache, const char* key,
                                         const choc::value::SimpleStringDictionary& dictionary,
                                         const std::vector<std::string>& objects)
        {
            std::string entry;

            auto writeU32 = [&] (uint32_t v)
            {
                char bytes[sizeof (uint32_t)];
                choc::memory::writeLittleEndian (bytes, v);
                entry.append (bytes, sizeof (bytes));
            };

            entry.append (cacheEntryMagic, 4);
            writeU32 (cacheEntryVersion);
            writeU32 (static_cast<uint32_t> (dictionary.getRawDataSize()));
            entry.append (dictionary.getRawData(), dictionary.getRawDataSize());
            writeU32 (static_cast<uint32_t> (objects.size()));

            for (auto& o : objects)
            {
                writeU32 (static_cast<uint32_t> (o.size()));
                entry.append (o);
            }

            cache.store (key, entry.data(), entry.size());
        }

        /// Returns false (and touches nothing) for a missing, truncated or
        /// foreign entry: anything that is not a well-formed set of object
        /// files for this machine is a miss, and the program is rebuilt.
        static bool loadObjectsFromCache (CacheDatabaseInterface& cache, const char* key,
                                          choc::value::SimpleStringDictionary& dictionary,
                                          std::vector<std::string>& objects)
        {
            auto size = cache.reload (key, nullptr, 0);

            if (size == 0)
                return false;

            std::string entry;
            entry.resize (static_cast<size_t> (size));

            if (cache.reload (key, entry.data(), size) != size)
                return false;

            size_t pos = 0;

            auto readU32 = [&] (uint32_t& v)
            {
                if (pos + sizeof (uint32_t) > entry.size())
                    return false;

                v = choc::memory::readLittleEndian<uint32_t> (entry.data() + pos);
                pos += sizeof (uint32_t);
                return true;
            };

            auto readBlock = [&] (std::string_view& v)
            {
                uint32_t n = 0;

                if (! readU32 (n) || pos + n > entry.size())
                    return false;

                v = { entry.data() + pos, n };
                pos += n;
                return true;
            };

            if (entry.size() < 4 || entry.compare (0, 4, cacheEntryMagic) != 0)
                return false;

            pos = 4;
            uint32_t version = 0, numParts = 0;
            std::string_view dictionaryData;

            if (! (readU32 (version) && version == cacheEntryVersion
                    && readBlock (dictionaryData)
                    && readU32 (numParts) && numParts > 0))
                return false;

            std::vector<std::string> parts;

            for (uint32_t i = 0; i < numParts; ++i)
            {
                std::string_view o;

                if (! readBlock (o))
                    return false;

                parts.emplace_back (o);
            }

            if (pos != entry.size())
                return false;

            // Every part must at least parse as an object file before anything
            // is handed to the JIT.
            for (auto& o : parts)
            {
                auto buffer = ::llvm::MemoryBuffer::getMemBuffer ({ o.data(), o.size() }, {}, false);
                auto object = ::llvm::object::ObjectFile::createObjectFile (buffer->getMemBufferRef());

                if (! object)
                {
                    ::llvm::consumeError (object.takeError());
                    return false;
                }
            }

            dictionary.setRawData (dictionaryData.data(), dictionaryData.size());
            objects = std::move (parts);
            return true;
        }

        //==============================================================================
        void initialiseEndpointHandlers (LLVMCodeGenerator& codeGen, const std::vector<EndpointInfo>& endpointArray)
        {
            for (auto& endpoint : endpointArray)
            {
                auto handle = endpoint.handle;
                auto endpointID = endpoint.details.endpointID.toString();

                if (endpoint.details.isInput)
                {
                    if (endpoint.details.isStream())
                    {
                        auto& frameType = endpoint.endpoint.getSingleDataType();

                        inputStreams.push_back ({ handle,
                                                  codeGen.getStructMemberOffset (*codeGen.ioStruct, endpointID),
                                                  frameType.toChocType().getValueDataSize(),
                                                  codeGen.getPaddedTypeSize (frameType),
                                                  nativeTypeLayouts.get (frameType) });
                    }
                    else if (endpoint.details.isValue())
                    {
                        auto& valueType = endpoint.endpoint.getSingleDataType();
                        auto stateMember = StreamUtilities::getValueEndpointStructMemberName (endpointID);
                        auto isFloatScalar = valueType.isPrimitiveFloat32() || valueType.isPrimitiveFloat64();
                        auto stateMemberIndex = codeGen.stateStruct->indexOfMember (stateMember);
                        auto hasStateMember = stateMemberIndex >= 0;
                        auto stateOffset = hasStateMember ? codeGen.getStructMemberOffset (*codeGen.stateStruct, stateMember) : 0;

                        // A value the program can ramp is held as { value, increment, frames }
                        // (ValueStreamUtilities::getTypeForValueEndpoint).
                        size_t rampFramesOffset = 0, rampIncrementOffset = 0;
                        bool hasRampFrames = false;

                        if (hasStateMember)
                        {
                            auto& memberType = codeGen.stateStruct->getMemberType (static_cast<size_t> (stateMemberIndex));

                            if (auto rampStruct = memberType.getAsStructType())
                            {
                                if (rampStruct->hasMember (std::string_view ("frames")) && rampStruct->hasMember (std::string_view ("increment")))
                                {
                                    rampFramesOffset = stateOffset + codeGen.getStructMemberOffset (*rampStruct, std::string_view ("frames"));
                                    rampIncrementOffset = stateOffset + codeGen.getStructMemberOffset (*rampStruct, std::string_view ("increment"));
                                    hasRampFrames = true;
                                }
                            }
                        }

                        inputValues.push_back ({ handle,
                                                 codeGen.getPaddedTypeSize (valueType),
                                                 nativeTypeLayouts.get (valueType),
                                                 AST::getSetValueFunctionName (endpoint.endpoint),
                                                 nullptr,
                                                 stateOffset,
                                                 isFloatScalar && hasStateMember,
                                                 valueType.isPrimitiveFloat64(),
                                                 rampFramesOffset,
                                                 hasRampFrames,
                                                 rampIncrementOffset });

                        inputValues.back().readRange (endpoint.details.annotation);
                    }
                    else if (endpoint.details.isEvent())
                    {
                        for (auto& dataType : endpoint.endpoint.getDataTypes())
                            nativeTypeLayouts.get (dataType);
                    }
                }
                else
                {
                    if (endpoint.details.isStream())
                    {
                        auto& frameType = endpoint.endpoint.getSingleDataType();

                        outputStreams.push_back ({ handle,
                                                   codeGen.getStructMemberOffset (*codeGen.ioStruct, endpointID),
                                                   frameType.toChocType().getValueDataSize(),
                                                   codeGen.getPaddedTypeSize (frameType),
                                                   nativeTypeLayouts.get (frameType) });
                    }
                    else if (endpoint.details.isValue())
                    {
                        outputValues.push_back ({ handle,
                                                  codeGen.getStructMemberOffset (*codeGen.stateStruct, StreamUtilities::getValueEndpointStructMemberName (endpointID)),
                                                  nativeTypeLayouts.get (endpoint.endpoint.getSingleDataType()) });
                    }
                    else if (endpoint.details.isEvent())
                    {
                        auto& eventListType = *codeGen.stateStruct->getTypeForMember (endpointID);
                        auto eventEntryType = AST::castTo<AST::StructType> (eventListType.getArrayOrVectorElementType());

                        outputEvents.push_back ({ handle,
                                                  codeGen.getStructMemberOffset (*codeGen.stateStruct, EventHandlerUtilities::getEventCountStateMemberName (endpointID)),
                                                  codeGen.getStructMemberOffset (*codeGen.stateStruct, endpointID),
                                                  codeGen.getStructPaddedSize (*eventEntryType),
                                                  codeGen.getStructMemberOffset (*eventEntryType, 1) });

                        for (uint32_t i = 0; i < endpoint.details.dataTypes.size(); ++i)
                        {
                            auto memberIndex = eventEntryType->indexOfMember ("value_" + std::to_string (i));

                            auto& type = (memberIndex >= 0) ? eventEntryType->getMemberType (static_cast<size_t> (memberIndex)) : eventEntryType->context.allocator.createVoidType();

                            if (memberIndex < 0)
                                memberIndex = 0;

                            outputEvents.back().eventTypeHandlers.push_back ({ static_cast<uint32_t> (codeGen.getStructMemberOffset (*eventEntryType, static_cast<uint32_t> (memberIndex))),
                                                                               nativeTypeLayouts.get (type) });
                        }
                    }
                }
            }
        }

        template <typename List>
        auto& getEndpointInfo (const List& endpoints, EndpointHandle handle)
        {
            for (auto& e : endpoints)
                if (e.handle == handle)
                    return e;

            CMAJ_ASSERT_FALSE;
        }

        template <typename List>
        const typename List::value_type* findEndpointInfo (const List& endpoints, EndpointHandle handle) const
        {
            for (auto& e : endpoints)
                if (e.handle == handle)
                    return std::addressof (e);

            return nullptr;
        }

        template <typename Fn>
        void loadFunction (Fn& f, std::string_view name)
        {
            f = reinterpret_cast<Fn> (lljit.findSymbol (name));
            CMAJ_ASSERT (f != nullptr);
        }
    };


    //==============================================================================
    struct JITInstance
    {
        JITInstance (std::shared_ptr<LinkedCode> cc, int32_t s, double f) : code (std::move (cc)), sessionID (s), frequency (f)
        {
            stateMemory.resize (code->stateSize);
            statePointer = static_cast<uint8_t*> (stateMemory.data());

            ioMemory.resize (code->ioSize);
            ioPointer = static_cast<uint8_t*> (ioMemory.data());

            advanceOneFrameFn = code->advanceOneFrameFn;
            advanceBlockFn = code->advanceBlockFn;

            tangentWidth = code->tangentWidth;

            if (tangentWidth > 0)
            {
                auto roundUp = [] (size_t n) { return (n + LinkedCode::alignmentBytes - 1) & ~(LinkedCode::alignmentBytes - 1); };
                tangentStateStride = roundUp (code->stateSize);
                tangentIOStride = roundUp (code->ioSize);
                tangentStateMemory.resize (tangentStateStride * tangentWidth);
                tangentIOMemory.resize (tangentIOStride * tangentWidth);

                for (uint32_t i = 0; i < tangentWidth; ++i)
                {
                    tangentStatePointers.push_back (static_cast<uint8_t*> (tangentStateMemory.data()) + i * tangentStateStride);
                    tangentIOPointers.push_back (static_cast<uint8_t*> (tangentIOMemory.data()) + i * tangentIOStride);
                }

                seedsToDeliver.reserve (code->inputValues.size());
                seedDisplacements.resize (code->inputValues.size());
            }

            reset();
        }

        //==============================================================================
        std::shared_ptr<LinkedCode> code;
        choc::AlignedMemoryBlock<LinkedCode::alignmentBytes> stateMemory, ioMemory;

        AdvanceOneFrameFn advanceOneFrameFn = {};
        AdvanceBlockFn    advanceBlockFn = {};

        uint8_t* statePointer = nullptr;
        uint8_t* ioPointer = nullptr;
        const int sessionID;
        const double frequency;

        // Tangent lanes: one shadow copy of the state and of the IO block per lane,
        // laid out back to back and aligned like the originals. Lane i of the
        // shadow state holds d(state)/d(seed_i); lane i of the shadow IO holds the
        // block's d(outputs)/d(seed_i). See PerformerInterface::advanceWithTangents.
        uint32_t tangentWidth = 0;
        size_t tangentStateStride = 0, tangentIOStride = 0;
        choc::AlignedMemoryBlock<LinkedCode::alignmentBytes> tangentStateMemory, tangentIOMemory;
        std::vector<void*> tangentStatePointers, tangentIOPointers;

        // The endpoints seeded since the last advanceWithTangents(): their seeds
        // are still owed to the program (see deliverPendingSeeds). Each endpoint
        // appears once, so the capacity reserved in the constructor is never
        // exceeded and nothing allocates on the calling thread.
        std::vector<const LinkedCode::InputValueEndpoint*> seedsToDeliver;

        // Where delivering a seed last moved each input value (parallel to
        // code->inputValues): the bits the host had set and the bits the knob was
        // sent to. The next seed on a knob that is still where the last one left
        // it puts back exactly what the host set (see deliverSeed).
        struct SeedDisplacement
        {
            uint64_t original = 0, moved = 0;
            bool active = false;
        };

        std::vector<SeedDisplacement> seedDisplacements;

        //==============================================================================
        Result reset() noexcept
        {
            stateMemory.clear();
            ioMemory.clear();

            // the lanes describe the state that has just been thrown away, and a
            // seed not yet delivered was meant for it
            if (tangentWidth > 0)
            {
                tangentStateMemory.clear();
                tangentIOMemory.clear();
                seedsToDeliver.clear();

                for (auto& d : seedDisplacements)
                    d = {};
            }

            int processorID = 0;
            code->initialiseFn (statePointer, &processorID, sessionID, frequency);

            return Result::Ok;
        }

        void advance (uint32_t framesToAdvance) noexcept
        {
            if (advanceOneFrameFn)
                advanceOneFrameFn (statePointer, ioPointer);
            else
                advanceBlockFn (statePointer, ioPointer, framesToAdvance);
        }

        //==============================================================================
        uint32_t getTangentWidth() const noexcept   { return tangentWidth; }

        Result clearTangents() noexcept
        {
            if (tangentWidth == 0)
                return Result::TangentsNotAvailable;

            tangentStateMemory.clear();
            tangentIOMemory.clear();
            seedsToDeliver.clear();
            return Result::Ok;
        }

        /// Adds the seed to the lane's copy of the endpoint's value slot. The
        /// program's own state is not touched here: whatever the seed needs from
        /// the program happens once, at the next advanceWithTangents(), when the
        /// order in which the host set, restored and seeded no longer matters.
        Result seedTangent (uint32_t lane, EndpointHandle handle, double value) noexcept
        {
            if (tangentWidth == 0)
                return Result::TangentsNotAvailable;

            if (lane >= tangentWidth)
                return Result::InvalidTangentLane;

            auto* info = code->findEndpointInfo (code->inputValues, handle);

            if (info == nullptr || ! info->canSeed)
                return Result::InvalidEndpointHandle;

            auto* target = static_cast<uint8_t*> (tangentStatePointers[lane]) + info->stateOffset;

            if (info->isFloat64)
                *reinterpret_cast<double*> (target) += value;
            else
                *reinterpret_cast<float*> (target) += static_cast<float> (value);

            if (std::find (seedsToDeliver.begin(), seedsToDeliver.end(), info) == seedsToDeliver.end())
                seedsToDeliver.push_back (info);

            return Result::Ok;
        }

        /// Where delivering a seed may send a settled knob: a float next to `v`, or
        /// `v` itself when there is nowhere sound to go. The move exists to make
        /// the program see a *changed* value (see deliverPendingSeeds); it must
        /// not make it see a different *program*.
        ///
        ///  - A non-finite value stays (and is not re-sent: a ramp towards
        ///    infinity computes `inf - inf`).
        ///  - Zero stays. Programs switch on it (`if (fatigue > 0)`, `amount == 0
        ///    ? dry : wet`) and no float next to zero is zero.
        ///  - A choice (an endpoint annotated `discrete`, `boolean` or with a
        ///    `text` list of options) stays: its value is a label, not a quantity.
        ///  - Otherwise the lowest mantissa bit is toggled, unless that leaves the
        ///    range the endpoint declares (`min` / `max`) or lands on zero; then
        ///    the neighbour on the other side is taken, the one *inside* the
        ///    range. A knob at the top of its range goes one step down, never one
        ///    step past the clamp that consumes it. The exception is a knob on a
        ///    whole number that moves in whole-number steps (a MIDI note at 127):
        ///    one step inward is a different integer to a program that truncates
        ///    it, so it stays.
        template <typename FloatType, typename IntType>
        static FloatType getNeighbourForSeed (FloatType v, const LinkedCode::InputValueEndpoint& info) noexcept
        {
            if (! std::isfinite (v) || v == 0 || info.isChoice)
                return v;

            const auto toFloat = [] (IntType bits)
            {
                FloatType f;
                memcpy (std::addressof (f), std::addressof (bits), sizeof (f));
                return f;
            };

            const auto isInsideRange = [&info] (FloatType f)
            {
                return ! ((info.hasMinimum && static_cast<double> (f) < info.minimum)
                           || (info.hasMaximum && static_cast<double> (f) > info.maximum));
            };

            const auto isSound = [&] (FloatType candidate)
            {
                return std::isfinite (candidate) && candidate != 0
                        && (isInsideRange (candidate) || ! isInsideRange (v));
            };

            IntType bits;
            memcpy (std::addressof (bits), std::addressof (v), sizeof (bits));

            // (sign and magnitude: adding to the bits moves away from zero)
            const auto toggled = toFloat (bits ^ IntType (1));

            if (isSound (toggled))
                return toggled;

            if (info.hasWholeNumberStep && v == std::floor (v))
                return v;

            const auto otherSide = toFloat ((bits & IntType (1)) != 0 ? bits + IntType (1) : bits - IntType (1));
            return isSound (otherSide) ? otherSide : v;
        }

        template <typename FloatType, typename IntType>
        void deliverSeed (const LinkedCode::InputValueEndpoint& info) noexcept
        {
            if (info.setValue == nullptr)
                return;

            FloatType value;
            memcpy (std::addressof (value), statePointer + info.stateOffset, sizeof (value));

            if (! std::isfinite (value))
                return;

            auto& displacement = seedDisplacements[static_cast<size_t> (std::addressof (info) - code->inputValues.data())];

            if (info.hasRampFrames)
            {
                int32_t frames;
                memcpy (std::addressof (frames), statePointer + info.rampFramesOffset, sizeof (frames));

                if (frames != 0)
                {
                    FloatType increment;
                    memcpy (std::addressof (increment), statePointer + info.rampIncrementOffset, sizeof (increment));

                    // what the ramp makes of the value on the next frame, in the
                    // endpoint's own arithmetic (an increment too small to register
                    // counts as no movement, exactly as it does for the program)
                    const FloatType next = value + increment;

                    if (! (next == value))
                    {
                        displacement.active = false;   // the host has moved the knob itself
                        return;
                    }
                }
            }

            const auto bitsOf = [] (FloatType f)
            {
                IntType bits;
                memcpy (std::addressof (bits), std::addressof (f), sizeof (bits));
                return static_cast<uint64_t> (bits);
            };

            auto target = value;

            if (displacement.active && displacement.moved == bitsOf (value))
            {
                // still where the last seed left it: back to what the host set,
                // bit for bit, so that window after window does not walk the knob
                const auto original = static_cast<IntType> (displacement.original);
                memcpy (std::addressof (target), std::addressof (original), sizeof (target));
                displacement.active = false;
            }
            else
            {
                target = getNeighbourForSeed<FloatType, IntType> (value, info);
                displacement = { bitsOf (value), bitsOf (target), bitsOf (target) != bitsOf (value) };
            }

            // A knob with nowhere to go is re-sent as it is: a one-frame ramp of
            // zero, which still makes a graph copy the value, and the seed with
            // it, into the nodes it feeds.
            info.setValue (statePointer, std::addressof (target), 0);
        }

        /// Gives the program the seeds placed since the last advanceWithTangents().
        ///
        /// Two things stand between a seed in an endpoint's value slot and the
        /// arithmetic it is meant to reach:
        ///
        ///  - A block-processing program copies a value endpoint into the nodes
        ///    it feeds only on frames where a ramp on it is active.
        ///
        ///  - Programs cache what they derive from a knob behind a change test,
        ///    `if (tau != cachedTau) { cachedTau = tau; coefficient = exp (...); }`.
        ///    A shadow trainer restores a snapshot of the live program (every
        ///    cache warm), seeds and advances: the test fails, the coefficient is
        ///    not recomputed, and its lane stays exactly zero although the output
        ///    does depend on the knob through it. The derivative that is wanted
        ///    is the limit of "restore, move the knob by h, advance" as h goes to
        ///    zero, and in every one of those runs the test fires.
        ///
        /// Both are answered by making the seeded endpoint present a *changed*
        /// value on the first frame. If a ramp that moves the knob is already
        /// pending (the host has just set it to something new) that is the case
        /// and nothing is done: re-sending anything would cancel the ramp. If
        /// the program would see a value bit-identical to the one it saw last
        /// (the endpoint is settled, or the host re-sent the value it already
        /// had), the knob is sent to a neighbouring float, a one-frame ramp of
        /// one unit in the last place. The copy runs, the change test fires, and
        /// the coefficient is recomputed with the seed in place, at a knob value
        /// that differs from the host's by the smallest amount the type can
        /// express. The next seed on the same knob sends it back to the host's
        /// own bits (the displacement is remembered per endpoint), so a host
        /// that seeds window after window does not walk the knob away.
        ///
        /// Some knobs are not moved (getNeighbourForSeed lists them: zero,
        /// non-finite values, choices, whole-number steps at the edge of their
        /// range). Those are re-sent as they are, which does the first job and
        /// not the second: after a warm restore, a coefficient cached behind a
        /// change test on such a knob keeps a zero lane.
        ///
        /// This runs at the advance rather than in seedTangent() because only
        /// then is the question "what will the program see next?" settled: a
        /// host may set after seeding, seed two lanes on one endpoint, or restore
        /// a snapshot after seeding, and a nudge applied at seed time would be
        /// cancelled by the first, doubled back by the second and overwritten by
        /// the third.
        ///
        /// What it cannot reach: a cache keyed on something coarser than the
        /// knob (a float64 knob compared after rounding to float32, an integer
        /// derived from it). One unit in the last place does not change such a
        /// key, the program's own derivative there is zero, and the lane says so.
        void deliverPendingSeeds() noexcept
        {
            for (auto* info : seedsToDeliver)
            {
                if (info->isFloat64)
                    deliverSeed<double, uint64_t> (*info);
                else
                    deliverSeed<float, uint32_t> (*info);
            }

            seedsToDeliver.clear();
        }

        /// Advances the program and its tangent lanes together. The shadow IO is
        /// cleared first: the derivative accumulates into its output frames the way
        /// the program accumulates into the real ones, and a lane the host never
        /// reads must not grow across blocks. Input-stream tangents stay zero.
        void advanceWithTangents (uint32_t framesToAdvance) noexcept
        {
            deliverPendingSeeds();
            tangentIOMemory.clear();

            if (code->advanceOneFrameWithTangentsFn)
                code->advanceOneFrameWithTangentsFn (statePointer, tangentStatePointers.data(), ioPointer, tangentIOPointers.data());
            else
                code->advanceBlockWithTangentsFn (statePointer, tangentStatePointers.data(), ioPointer, tangentIOPointers.data(), framesToAdvance);
        }

        Result copyTangentOutputFrames (uint32_t lane, EndpointHandle handle, void* dest, uint32_t numFrames) noexcept
        {
            if (tangentWidth == 0)
                return Result::TangentsNotAvailable;

            if (lane >= tangentWidth)
                return Result::InvalidTangentLane;

            auto* info = code->findEndpointInfo (code->outputStreams, handle);

            if (info == nullptr)
                return Result::InvalidEndpointHandle;

            auto* source = static_cast<uint8_t*> (tangentIOPointers[lane]) + info->addressOffset;

            if (info->frameSize == info->frameStride)
            {
                memcpy (dest, source, info->frameSize * numFrames);
            }
            else
            {
                auto d = static_cast<uint8_t*> (dest);

                for (uint32_t i = 0; i < numFrames; ++i)
                {
                    info->frameLayout->copyNativeToPacked (d, source);
                    d += info->frameSize;
                    source += info->frameStride;
                }
            }

            return Result::Ok;
        }

        std::function<Result(void*, uint32_t)> createCopyOutputValueFunction (const EndpointInfo& e)
        {
            if (e.details.isStream())
            {
                auto& info = code->getEndpointInfo (code->outputStreams, e.handle);
                auto* source = ioPointer + info.addressOffset;
                auto destStride = info.frameSize;
                auto sourceStride = info.frameStride;

                if (destStride == sourceStride)
                {
                    return [source, destStride] (void* destBuffer, uint32_t numFrames) -> Result
                    {
                        memcpy (destBuffer, source, destStride * numFrames);
                        memset (source, 0, destStride * numFrames);
                        return Result::Ok;
                    };
                }
                else
                {
                    auto* frameLayout = info.frameLayout.get();

                    return [source, destStride, sourceStride, frameLayout] (void* destBuffer, uint32_t numFrames) -> Result
                    {
                        auto dest = static_cast<uint8_t*> (destBuffer);
                        auto src = source;

                        for (uint32_t i = 0; i < numFrames; ++i)
                        {
                            frameLayout->copyNativeToPacked (dest, src);
                            dest += destStride;
                            src += sourceStride;
                        }

                        memset (source, 0, sourceStride * numFrames);
                        return Result::Ok;
                    };
                }
            }
            else
            {
                auto& info = code->getEndpointInfo (code->outputValues, e.handle);
                auto* source = statePointer + info.addressOffset;
                auto layout = info.layout.get();

                return [layout, source] (void* destBuffer, uint32_t) -> Result
                {
                    layout->copyNativeToPacked (destBuffer, source);
                    return Result::Ok;
                };
            }
        }

        std::function<void(const void*, uint32_t, uint32_t)> createSetInputStreamFramesFunction (const EndpointInfo& e)
        {
            auto& info = code->getEndpointInfo (code->inputStreams, e.handle);
            auto* dest = ioPointer + info.addressOffset;
            auto destStride = info.frameStride;
            auto sourceStride = info.frameSize;

            if (destStride == sourceStride)
            {
                return [dest, destStride] (const void* sourceData, uint32_t numFrames, uint32_t numTrailingFramesToClear)
                {
                    auto source = static_cast<const uint8_t*> (sourceData);
                    auto size = destStride * numFrames;
                    memcpy (dest, source, size);

                    if (numTrailingFramesToClear != 0)
                        memset (dest + size, 0, numTrailingFramesToClear * destStride);
                };
            }
            else
            {
                auto* frameLayout = info.frameLayout.get();

                return [dest, destStride, sourceStride, frameLayout] (const void* sourceData, uint32_t numFrames, uint32_t numTrailingFramesToClear)
                {
                    auto source = static_cast<const uint8_t*> (sourceData);
                    auto d = dest;

                    for (uint32_t i = 0; i < numFrames; ++i)
                    {
                        frameLayout->copyPackedToNative (d, source);
                        d += destStride;
                        source += sourceStride;
                    }

                    if (numTrailingFramesToClear != 0)
                        memset (d, 0, numTrailingFramesToClear * destStride);
                };
            }
        }

        auto createSetInputValueFunction (const EndpointInfo& e)
        {
            auto& info = code->getEndpointInfo (code->inputValues, e.handle);
            auto* layout = info.layout.get();
            auto setValueFn = info.setValue;
            auto state = statePointer;
            choc::AlignedMemoryBlock<16> tempBuffer (info.dataSize);

            return [setValueFn, state, layout, tempBuffer] (const void* valueData, uint32_t numFramesToReachValue) mutable
            {
                auto* buffer = tempBuffer.data();
                layout->copyPackedToNative (buffer, valueData);
                setValueFn (state, buffer, numFramesToReachValue);
            };
        }

        std::function<void(const void*)> createSendEventFunction (const EndpointInfo&, const AST::TypeBase& type, const AST::Function& f)
        {
            auto eventType = type.toChocType();
            auto name = AST::getEventHandlerFunctionName (f);
            auto state = statePointer;

            void* call = code->lljit.findSymbol (name);
            CMAJ_ASSERT (call != nullptr);

            if (type.isVoid())              return [call, state] (const void*)      { using F = void(*)(void*);           reinterpret_cast<F> (call) (state); };
            if (type.isPrimitiveInt32())    return [call, state] (const void* data) { using F = void(*)(void*, int32_t);  reinterpret_cast<F> (call) (state, *static_cast<const int32_t*>  (data)); };
            if (type.isPrimitiveInt64())    return [call, state] (const void* data) { using F = void(*)(void*, int64_t);  reinterpret_cast<F> (call) (state, *static_cast<const int64_t*>  (data)); };
            if (type.isPrimitiveFloat32())  return [call, state] (const void* data) { using F = void(*)(void*, float);    reinterpret_cast<F> (call) (state, *static_cast<const float*>    (data)); };
            if (type.isPrimitiveFloat64())  return [call, state] (const void* data) { using F = void(*)(void*, double);   reinterpret_cast<F> (call) (state, *static_cast<const double*>   (data)); };
            if (type.isPrimitiveBool())     return [call, state] (const void* data) { using F = void(*)(void*, int32_t);  reinterpret_cast<F> (call) (state, *static_cast<const int32_t*>  (data)); };
            if (type.isPrimitiveString())   return [call, state] (const void* data) { using F = void(*)(void*, uint32_t); reinterpret_cast<F> (call) (state, *static_cast<const uint32_t*> (data)); };

            auto& layout = *code->nativeTypeLayouts.find (type);

            if (layout.requiresPacking())
            {
                choc::AlignedMemoryBlock<16> scratch (layout.getNativeSize());

                return [call, state, scratch, &layout] (const void* data) mutable
                {
                    layout.copyPackedToNative (scratch.data(), data);
                    using F = void(*)(void*, const void*);
                    reinterpret_cast<F> (call) (state, scratch.data());
                };
            }

            return [call, state] (const void* data)
            {
                using F = void(*)(void*, const void*);
                reinterpret_cast<F> (call) (state, data);
            };
        }

        auto createGetNumOutputEventsFunction (const EndpointInfo& e)
        {
            auto& info = code->getEndpointInfo (code->outputEvents, e.handle);
            auto* count = reinterpret_cast<uint32_t*> (statePointer + info.eventCountAddressOffset);
            return [count] { return *count; };
        }

        auto createResetEventCountFunction (const EndpointInfo& e)
        {
            auto& info = code->getEndpointInfo (code->outputEvents, e.handle);
            auto* count = reinterpret_cast<uint32_t*> (statePointer + info.eventCountAddressOffset);
            return [count] { *count = 0; };
        }

        auto createGetEventTypeIndexFunction (const EndpointInfo& e)
        {
            auto& info = code->getEndpointInfo (code->outputEvents, e.handle);
            auto* firstTypeEntry = statePointer + info.eventListStartAddressOffset + info.typeFieldOffset;
            auto stride = info.eventListElementStride;

            return [firstTypeEntry, stride] (uint32_t index)
            {
                return *reinterpret_cast<uint32_t*> (firstTypeEntry + (index * stride));
            };
        }

        auto createReadOutputEventFunction (const EndpointInfo& e)
        {
            auto& info = code->getEndpointInfo (code->outputEvents, e.handle);
            auto* firstListEntry = statePointer + info.eventListStartAddressOffset;
            auto typeFieldOffset = info.typeFieldOffset;
            auto stride = info.eventListElementStride;
            choc::span<LinkedCode::OutputEventEndpoint::EventTypeHandler> eventTypeHandlers (info.eventTypeHandlers);

            return [firstListEntry, stride, typeFieldOffset, eventTypeHandlers] (uint32_t index, void* dataBuffer)
            {
                auto eventEntry = firstListEntry + index * stride;

                auto frame = *reinterpret_cast<uint32_t*> (eventEntry);
                auto type = *reinterpret_cast<uint32_t*> (eventEntry + typeFieldOffset);

                CMAJ_ASSERT (type < eventTypeHandlers.size());
                auto& handler = eventTypeHandlers[type];
                handler.layout->copyNativeToPacked (dataBuffer, eventEntry + handler.offset);

                return frame;
            };
        }

        choc::value::StringDictionary& getDictionary()  { return code->stringDictionary; }
    };

    PerformerInterface* createPerformer (std::shared_ptr<LinkedCode> code)
    {
        return choc::com::create<PerformerBase<JITInstance>> (code, engine)
                 .getWithIncrementedRefCount();
    }
};

//==============================================================================
struct Factory : public choc::com::ObjectWithAtomicRefCount<EngineFactoryInterface, Factory>
{
    virtual ~Factory() = default;
    const char* getName() override      { return "llvm"; }

    EngineInterface* createEngine (const char* engineCreationOptions) override
    {
        try
        {
            return choc::com::create<EngineBase<LLVMEngine>> (engineCreationOptions).getWithIncrementedRefCount();
        }
        catch (...) {}

        return {};
    }
};

EngineFactoryPtr createEngineFactory()   { return choc::com::create<Factory>(); }

//==============================================================================
std::string generateAssembler (const cmaj::ProgramInterface& p,
                               const cmaj::BuildSettings& buildSettings,
                               const choc::value::Value& options)
{
    std::unique_ptr<::llvm::TargetMachine> targetMachine;

    if (! options.hasObjectMember ("targetTriple"))
    {
        if (auto machineBuilder = ::llvm::orc::JITTargetMachineBuilder::detectHost())
        {
            auto& opts = machineBuilder->getOptions();
            opts.ExceptionModel = ::llvm::ExceptionHandling::None;
            opts.setFPDenormalMode (::llvm::DenormalMode::getPositiveZero());

            machineBuilder->setCodeGenOptLevel (LLVMCodeGenerator::getCodeGenOptLevel (buildSettings.getOptimisationLevel()));

            if (auto t = machineBuilder->createTargetMachine())
                targetMachine = std::move (*t);
        }
    }
    else
    {
        ::llvm::SmallVector<std::string, 16> attributes {};
        targetMachine.reset (::llvm::EngineBuilder().selectTarget (::llvm::Triple (options["targetTriple"].toString()), {}, {}, attributes));

        if (! targetMachine)
            return "Failed to create target machine - is the target triple valid?";
    }

    std::string targetFormat;

    if (options.hasObjectMember ("targetFormat"))
        targetFormat = options["targetFormat"].toString();

    auto targetTriple = targetMachine->getTargetTriple();
    auto dataLayout = targetMachine->createDataLayout();

    choc::value::SimpleStringDictionary stringDictionary;

    LLVMCodeGenerator generator (AST::getProgram (p),
                                 options,
                                 buildSettings,
                                 targetTriple.str(),
                                 dataLayout,
                                 stringDictionary,
                                 false);

    if (generator.generate())
    {
        // "ir": the optimised module as text, what the back-end is given
        if (targetFormat == "ir")
            return generator.printIR();

        return generator.printAssembly (*targetMachine, targetFormat == "obj");
    }

    return {};
}

#endif // CMAJ_ENABLE_PERFORMER_LLVM

void addTargetIfAvailable (std::vector<std::string>& targets, std::string target)
{
    ::llvm::SmallVector<std::string, 16> attributes {};

    std::unique_ptr<::llvm::TargetMachine> targetMachine (::llvm::EngineBuilder().selectTarget (::llvm::Triple (std::string (target)), {}, {}, attributes));

    if (targetMachine)
        targets.push_back ("llvm-" + target);
}

std::vector<std::string> getAssemberTargets()
{
    std::vector<std::string> result;

    result.push_back ("llvm");

    addTargetIfAvailable (result, "arm64");
    addTargetIfAvailable (result, "x86_64");
    addTargetIfAvailable (result, "wasm32");
    addTargetIfAvailable (result, "riscv64");
    addTargetIfAvailable (result, "hexagon");

    return result;
}

//==============================================================================
template <typename Type>
static uint32_t roundUp (Type size, uint32_t granularity)
{
    return (static_cast<uint32_t> (size) + (granularity - 1u)) & ~(granularity - 1u);
}

#if CMAJ_ENABLE_CODEGEN_LLVM_WASM
webassembly::WebAssemblyModule generateWebAssembly (const ProgramInterface& p, const BuildSettings& buildSettings,
                                                    bool useSIMD, bool createWAST)
{
    initialiseLLVM();

    std::unique_ptr<::llvm::TargetMachine> targetMachine;
    ::llvm::SmallVector<std::string, 16> attributes {};
    targetMachine.reset (::llvm::EngineBuilder().selectTarget (::llvm::Triple ("wasm32"), {}, {}, attributes));

    if (useSIMD)
        targetMachine->setTargetFeatureString ("+simd128");

    if (! targetMachine)
        throw std::runtime_error ("Failed to create WASM target machine");

    auto targetTriple = targetMachine->getTargetTriple();
    auto dataLayout = targetMachine->createDataLayout();

    auto& program = AST::getProgram (p);
    auto& mainProcessor = program.getMainProcessor();

    webassembly::WebAssemblyModule m;
    m.stateStructType = *mainProcessor.findStruct (mainProcessor.getStrings().stateStructName);
    m.ioStructType    = *mainProcessor.findStruct (mainProcessor.getStrings().ioStructName);

    auto options = choc::value::createObject ("options");

    if (useSIMD)
        options.addMember ("wasm-simd", true);

    auto generator = std::make_shared<LLVMCodeGenerator> (program,
                                                          options,
                                                          buildSettings,
                                                          targetTriple.str(),
                                                          dataLayout,
                                                          m.stringDictionary,
                                                          true);

    if (generator->generate())
    {
        m.binaryWASMData = generator->printAssembly (*targetMachine, ! createWAST);

        m.nativeTypeLayouts.createLayout = [generator] (const AST::TypeBase& type)
        {
            return generator->createNativeTypeLayout (type);
        };

        m.getChocType = [] (const AST::TypeBase& t)
        {
            return t.toChocType();
        };

        auto stateStructSize = roundUp (m.nativeTypeLayouts.get (*m.stateStructType)->getNativeSize(), 16);
        auto ioStructSize    = roundUp (m.nativeTypeLayouts.get (*m.ioStructType)->getNativeSize(), 16);
        auto scratchSpace    = 65536u;

        // Seem to need to leave plenty of space at the bottom of the address range for
        // the wasm to use for its static data
        m.stackTop = roundUp (m.binaryWASMData.size(), 16) + roundUp (buildSettings.getMaxStackSize(), 65536);
        m.stateStructAddress = m.stackTop;
        m.ioStructAddress = m.stateStructAddress + stateStructSize;
        m.scratchSpaceAddress = m.ioStructAddress + ioStructSize;
        m.initialNumMemPages = (m.scratchSpaceAddress + scratchSpace + 65535) / 65536;

        return m;
    }

    return {};
}
#endif

CHOC_REGISTER_OPEN_SOURCE_LICENCE (LLVM, R"(
==============================================================================
The LLVM Project is under the Apache License v2.0 with LLVM Exceptions:
==============================================================================

                                 Apache License
                           Version 2.0, January 2004
                        http://www.apache.org/licenses/

    TERMS AND CONDITIONS FOR USE, REPRODUCTION, AND DISTRIBUTION

    1. Definitions.

      "License" shall mean the terms and conditions for use, reproduction,
      and distribution as defined by Sections 1 through 9 of this document.

      "Licensor" shall mean the copyright owner or entity authorized by
      the copyright owner that is granting the License.

      "Legal Entity" shall mean the union of the acting entity and all
      other entities that control, are controlled by, or are under common
      control with that entity. For the purposes of this definition,
      "control" means (i) the power, direct or indirect, to cause the
      direction or management of such entity, whether by contract or
      otherwise, or (ii) ownership of fifty percent (50%) or more of the
      outstanding shares, or (iii) beneficial ownership of such entity.

      "You" (or "Your") shall mean an individual or Legal Entity
      exercising permissions granted by this License.

      "Source" form shall mean the preferred form for making modifications,
      including but not limited to software source code, documentation
      source, and configuration files.

      "Object" form shall mean any form resulting from mechanical
      transformation or translation of a Source form, including but
      not limited to compiled object code, generated documentation,
      and conversions to other media types.

      "Work" shall mean the work of authorship, whether in Source or
      Object form, made available under the License, as indicated by a
      copyright notice that is included in or attached to the work
      (an example is provided in the Appendix below).

      "Derivative Works" shall mean any work, whether in Source or Object
      form, that is based on (or derived from) the Work and for which the
      editorial revisions, annotations, elaborations, or other modifications
      represent, as a whole, an original work of authorship. For the purposes
      of this License, Derivative Works shall not include works that remain
      separable from, or merely link (or bind by name) to the interfaces of,
      the Work and Derivative Works thereof.

      "Contribution" shall mean any work of authorship, including
      the original version of the Work and any modifications or additions
      to that Work or Derivative Works thereof, that is intentionally
      submitted to Licensor for inclusion in the Work by the copyright owner
      or by an individual or Legal Entity authorized to submit on behalf of
      the copyright owner. For the purposes of this definition, "submitted"
      means any form of electronic, verbal, or written communication sent
      to the Licensor or its representatives, including but not limited to
      communication on electronic mailing lists, source code control systems,
      and issue tracking systems that are managed by, or on behalf of, the
      Licensor for the purpose of discussing and improving the Work, but
      excluding communication that is conspicuously marked or otherwise
      designated in writing by the copyright owner as "Not a Contribution."

      "Contributor" shall mean Licensor and any individual or Legal Entity
      on behalf of whom a Contribution has been received by Licensor and
      subsequently incorporated within the Work.

    2. Grant of Copyright License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      copyright license to reproduce, prepare Derivative Works of,
      publicly display, publicly perform, sublicense, and distribute the
      Work and such Derivative Works in Source or Object form.

    3. Grant of Patent License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      (except as stated in this section) patent license to make, have made,
      use, offer to sell, sell, import, and otherwise transfer the Work,
      where such license applies only to those patent claims licensable
      by such Contributor that are necessarily infringed by their
      Contribution(s) alone or by combination of their Contribution(s)
      with the Work to which such Contribution(s) was submitted. If You
      institute patent litigation against any entity (including a
      cross-claim or counterclaim in a lawsuit) alleging that the Work
      or a Contribution incorporated within the Work constitutes direct
      or contributory patent infringement, then any patent licenses
      granted to You under this License for that Work shall terminate
      as of the date such litigation is filed.

    4. Redistribution. You may reproduce and distribute copies of the
      Work or Derivative Works thereof in any medium, with or without
      modifications, and in Source or Object form, provided that You
      meet the following conditions:

      (a) You must give any other recipients of the Work or
          Derivative Works a copy of this License; and

      (b) You must cause any modified files to carry prominent notices
          stating that You changed the files; and

      (c) You must retain, in the Source form of any Derivative Works
          that You distribute, all copyright, patent, trademark, and
          attribution notices from the Source form of the Work,
          excluding those notices that do not pertain to any part of
          the Derivative Works; and

      (d) If the Work includes a "NOTICE" text file as part of its
          distribution, then any Derivative Works that You distribute must
          include a readable copy of the attribution notices contained
          within such NOTICE file, excluding those notices that do not
          pertain to any part of the Derivative Works, in at least one
          of the following places: within a NOTICE text file distributed
          as part of the Derivative Works; within the Source form or
          documentation, if provided along with the Derivative Works; or,
          within a display generated by the Derivative Works, if and
          wherever such third-party notices normally appear. The contents
          of the NOTICE file are for informational purposes only and
          do not modify the License. You may add Your own attribution
          notices within Derivative Works that You distribute, alongside
          or as an addendum to the NOTICE text from the Work, provided
          that such additional attribution notices cannot be construed
          as modifying the License.

      You may add Your own copyright statement to Your modifications and
      may provide additional or different license terms and conditions
      for use, reproduction, or distribution of Your modifications, or
      for any such Derivative Works as a whole, provided Your use,
      reproduction, and distribution of the Work otherwise complies with
      the conditions stated in this License.

    5. Submission of Contributions. Unless You explicitly state otherwise,
      any Contribution intentionally submitted for inclusion in the Work
      by You to the Licensor shall be under the terms and conditions of
      this License, without any additional terms or conditions.
      Notwithstanding the above, nothing herein shall supersede or modify
      the terms of any separate license agreement you may have executed
      with Licensor regarding such Contributions.

    6. Trademarks. This License does not grant permission to use the trade
      names, trademarks, service marks, or product names of the Licensor,
      except as required for reasonable and customary use in describing the
      origin of the Work and reproducing the content of the NOTICE file.

    7. Disclaimer of Warranty. Unless required by applicable law or
      agreed to in writing, Licensor provides the Work (and each
      Contributor provides its Contributions) on an "AS IS" BASIS,
      WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
      implied, including, without limitation, any warranties or conditions
      of TITLE, NON-INFRINGEMENT, MERCHANTABILITY, or FITNESS FOR A
      PARTICULAR PURPOSE. You are solely responsible for determining the
      appropriateness of using or redistributing the Work and assume any
      risks associated with Your exercise of permissions under this License.

    8. Limitation of Liability. In no event and under no legal theory,
      whether in tort (including negligence), contract, or otherwise,
      unless required by applicable law (such as deliberate and grossly
      negligent acts) or agreed to in writing, shall any Contributor be
      liable to You for damages, including any direct, indirect, special,
      incidental, or consequential damages of any character arising as a
      result of this License or out of the use or inability to use the
      Work (including but not limited to damages for loss of goodwill,
      work stoppage, computer failure or malfunction, or any and all
      other commercial damages or losses), even if such Contributor
      has been advised of the possibility of such damages.

    9. Accepting Warranty or Additional Liability. While redistributing
      the Work or Derivative Works thereof, You may choose to offer,
      and charge a fee for, acceptance of support, warranty, indemnity,
      or other liability obligations and/or rights consistent with this
      License. However, in accepting such obligations, You may act only
      on Your own behalf and on Your sole responsibility, not on behalf
      of any other Contributor, and only if You agree to indemnify,
      defend, and hold each Contributor harmless for any liability
      incurred by, or claims asserted against, such Contributor by reason
      of your accepting any such warranty or additional liability.

    END OF TERMS AND CONDITIONS

    APPENDIX: How to apply the Apache License to your work.

      To apply the Apache License to your work, attach the following
      boilerplate notice, with the fields enclosed by brackets "[]"
      replaced with your own identifying information. (Don't include
      the brackets!)  The text should be enclosed in the appropriate
      comment syntax for the file format. We also recommend that a
      file or class name and description of purpose be included on the
      same "printed page" as the copyright notice for easier
      identification within third-party archives.

    Copyright [yyyy] [name of copyright owner]

    Licensed under the Apache License, Version 2.0 (the "License");
    you may not use this file except in compliance with the License.
    You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

    Unless required by applicable law or agreed to in writing, software
    distributed under the License is distributed on an "AS IS" BASIS,
    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
    See the License for the specific language governing permissions and
    limitations under the License.


---- LLVM Exceptions to the Apache 2.0 License ----

As an exception, if, as a result of your compiling your source code, portions
of this Software are embedded into an Object form of such source code, you
may redistribute such embedded portions in such Object form without complying
with the conditions of Sections 4(a), 4(b) and 4(d) of the License.

In addition, if you combine or link compiled forms of this Software with
software that is licensed under the GPLv2 ("Combined Software") and if a
court of competent jurisdiction determines that the patent provision (Section
3), the indemnity provision (Section 9) or other Section of the License
conflicts with the conditions of the GPLv2, you may retroactively and
prospectively choose to deem waived or otherwise exclude such Section(s) of
the License, but only in their entirety and only with respect to the Combined
Software.

==============================================================================
Software from third parties included in the LLVM Project:
==============================================================================
The LLVM Project contains third party software which is under different license
terms. All such code will be identified clearly using at least one of two
mechanisms:
1) It will be in a separate directory tree with its own `LICENSE.txt` or
   `LICENSE` file at the top containing the specific license and restrictions
   which apply to that software, or
2) It will contain specific license and restriction terms at the top of every
   file.

==============================================================================
Legacy LLVM License (https://llvm.org/docs/DeveloperPolicy.html#legacy):
==============================================================================
University of Illinois/NCSA
Open Source License

Copyright (c) 2003-2019 University of Illinois at Urbana-Champaign.
All rights reserved.

Developed by:

    LLVM Team

    University of Illinois at Urbana-Champaign

    http://llvm.org

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal with
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

    * Redistributions of source code must retain the above copyright notice,
      this list of conditions and the following disclaimers.

    * Redistributions in binary form must reproduce the above copyright notice,
      this list of conditions and the following disclaimers in the
      documentation and/or other materials provided with the distribution.

    * Neither the names of the LLVM Team, University of Illinois at
      Urbana-Champaign, nor the names of its contributors may be used to
      endorse or promote products derived from this Software without specific
      prior written permission.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
CONTRIBUTORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS WITH THE
SOFTWARE.
)")

} // namespace cmaj::llvm

#endif // CMAJ_ENABLE_PERFORMER_LLVM || CMAJ_ENABLE_CODEGEN_LLVM_WASM
