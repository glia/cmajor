#
#     ,ad888ba,                              88
#    d8"'    "8b
#   d8            88,dba,,adba,   ,aPP8A.A8  88     The Cmajor Toolkit
#   Y8,           88    88    88  88     88  88
#    Y8a.   .a8P  88    88    88  88,   ,88  88     (C)2024 Cmajor Software Ltd
#     '"Y888Y"'   88    88    88  '"8bbP"Y8  88     https://cmajor.dev
#                                           ,88
#                                        888P"
#
#  The Cmajor project is subject to commercial or open-source licensing.
#  You may use it under the terms of the GPLv3 (see www.gnu.org/licenses), or
#  visit https://cmajor.dev to learn about our commercial licence options.
#
#  CMAJOR IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL WARRANTIES, WHETHER
#  EXPRESSED OR IMPLIED, INCLUDING MERCHANTABILITY AND FITNESS FOR PURPOSE, ARE
#  DISCLAIMED.

# Enzyme (automatic differentiation of LLVM IR, https://enzyme.mit.edu) compiled
# into the Cmajor compiler, so the LLVM back-end can emit forward-mode tangent
# derivatives of a program next to the program itself (BuildSettings::setTangentWidth,
# PerformerInterface::advanceWithTangents).
#
# Enzyme's own CMake expects an installed LLVM with its CMake package. The LLVM
# vendored here is a prebuilt tree of headers and static libraries, built with
# assertions (so LLVM_ENABLE_ABI_BREAKING_CHECKS is on): Enzyme must be compiled
# against exactly these headers, so this file builds its sources directly:
#   1. enzyme-tblgen, Enzyme's TableGen tool, linked to the vendored LLVMTableGen;
#   2. the derivative tables (*.inc) the tool generates from the .td files;
#   3. the three LLVM headers Enzyme patches to reach private members;
#   4. the cmaj_enzyme static library.
#
# Set CMAJ_ENZYME_SOURCE to an Enzyme checkout (the directory containing `enzyme/`)
# to enable it; leave it empty to build without autodiff support.

set (CMAJ_ENZYME_SOURCE "" CACHE PATH "Enzyme checkout (the directory containing enzyme/); empty builds without autodiff support")

function (CMAJ_ADD_ENZYME_TARGETS LLVM_PATH_ROOT LLVM_LIBRARY_DIR)
    if (TARGET cmaj_enzyme)
        return()
    endif()

    set (ENZYME_ROOT     ${CMAJ_ENZYME_SOURCE}/enzyme)
    set (ENZYME_SRC_DIR  ${ENZYME_ROOT}/Enzyme)
    set (ENZYME_GEN_DIR  ${CMAKE_BINARY_DIR}/cmaj_enzyme)
    set (LLVM_INCLUDE    ${LLVM_PATH_ROOT}/include)

    if (NOT EXISTS ${ENZYME_SRC_DIR}/EnzymeLogic.cpp)
        message (FATAL_ERROR "CMAJ_ENZYME_SOURCE (${CMAJ_ENZYME_SOURCE}) does not look like an Enzyme checkout")
    endif()

    message ("Enzyme autodiff:                  ${ENZYME_ROOT}")

    # 3. The patched LLVM headers (what enzyme/CMakeLists.txt does at configure time).
    file (MAKE_DIRECTORY ${ENZYME_GEN_DIR}/include/SCEV)

    file (READ ${LLVM_INCLUDE}/llvm/Analysis/ScalarEvolution.h ENZYME_HEADER_TEXT)
    string (REPLACE private public ENZYME_HEADER_TEXT "${ENZYME_HEADER_TEXT}")
    file (WRITE ${ENZYME_GEN_DIR}/include/SCEV/ScalarEvolution.h "${ENZYME_HEADER_TEXT}")

    file (READ ${LLVM_INCLUDE}/llvm/Analysis/TargetLibraryInfo.h ENZYME_HEADER_TEXT)
    string (REPLACE "class TargetLibraryInfo {" "class TargetLibraryInfo {public:" ENZYME_HEADER_TEXT "${ENZYME_HEADER_TEXT}")
    file (WRITE ${ENZYME_GEN_DIR}/include/SCEV/TargetLibraryInfo.h "${ENZYME_HEADER_TEXT}")

    file (READ ${LLVM_INCLUDE}/llvm/Transforms/Utils/ScalarEvolutionExpander.h ENZYME_HEADER_TEXT)
    file (WRITE ${ENZYME_GEN_DIR}/include/SCEV/ScalarEvolutionExpander.h "${ENZYME_HEADER_TEXT}")

    # 1. The TableGen tool. It runs on the build host; a universal build is fine.
    file (GLOB ENZYME_TBLGEN_SOURCES ${ENZYME_ROOT}/tools/enzyme-tblgen/*.cpp)
    add_executable (enzyme-tblgen ${ENZYME_TBLGEN_SOURCES})
    target_compile_features (enzyme-tblgen PRIVATE cxx_std_17)
    target_compile_options (enzyme-tblgen PRIVATE -w)
    target_include_directories (enzyme-tblgen PRIVATE ${LLVM_INCLUDE})
    target_compile_definitions (enzyme-tblgen PRIVATE __STDC_CONSTANT_MACROS __STDC_FORMAT_MACROS __STDC_LIMIT_MACROS)
    target_link_directories (enzyme-tblgen PRIVATE ${LLVM_PATH_ROOT}/${LLVM_LIBRARY_DIR})
    target_link_libraries (enzyme-tblgen PRIVATE LLVMTableGen LLVMTableGenCommon LLVMTableGenBasic
                                                 LLVMSupport LLVMDemangle LLVMTargetParser z)
    set_target_properties (enzyme-tblgen PROPERTIES FOLDER "Tablegenning")

    # 2. The derivative tables.
    set (ENZYME_TD ${ENZYME_SRC_DIR}/InstructionDerivatives.td)
    set (ENZYME_INC_FILES)

    foreach (GEN
             "BinopDerivatives.inc;-gen-binop-derivatives"
             "IntrinsicDerivatives.inc;-gen-intr-derivatives"
             "CallDerivatives.inc;-gen-call-derivatives"
             "InstructionDerivatives.inc;-gen-inst-derivatives"
             "BlasDerivatives.inc;-gen-blas-derivatives"
             "BlasAttributor.inc;-update-blas-declarations"
             "BlasTA.inc;-gen-blas-typeanalysis"
             "BlasDiffUse.inc;-gen-blas-diffuseanalysis")
        list (GET GEN 0 INC_NAME)
        list (GET GEN 1 INC_FLAG)

        add_custom_command (
            OUTPUT ${ENZYME_GEN_DIR}/${INC_NAME}
            COMMAND enzyme-tblgen ${INC_FLAG} -I ${ENZYME_SRC_DIR} ${ENZYME_TD} -o ${ENZYME_GEN_DIR}/${INC_NAME}
            DEPENDS enzyme-tblgen ${ENZYME_TD} ${ENZYME_SRC_DIR}/BlasDerivatives.td
            COMMENT "Enzyme tablegen: ${INC_NAME}")

        list (APPEND ENZYME_INC_FILES ${ENZYME_GEN_DIR}/${INC_NAME})
    endforeach()

    add_custom_target (cmaj_enzyme_tables DEPENDS ${ENZYME_INC_FILES})

    # 4. The library: Enzyme/*.cpp (not the opt driver), plus the type analysis.
    file (GLOB ENZYME_SOURCES ${ENZYME_SRC_DIR}/*.cpp)
    list (REMOVE_ITEM ENZYME_SOURCES ${ENZYME_SRC_DIR}/eopt.cpp)
    list (APPEND ENZYME_SOURCES
        ${ENZYME_SRC_DIR}/TypeAnalysis/TypeTree.cpp
        ${ENZYME_SRC_DIR}/TypeAnalysis/TypeAnalysis.cpp
        ${ENZYME_SRC_DIR}/TypeAnalysis/TypeAnalysisPrinter.cpp)

    add_library (cmaj_enzyme STATIC ${ENZYME_SOURCES})
    add_dependencies (cmaj_enzyme cmaj_enzyme_tables)
    target_compile_features (cmaj_enzyme PRIVATE cxx_std_17)
    # Hidden like the LLVM libraries (modules/CMakeLists.txt links those with
    # -hidden-l): a host that ends up with two copies of the performer library
    # in one process (the plug-in links it and loads a bundled copy) must not
    # let the second copy's Enzyme bind to the first's, or LLVM reports its
    # command-line options "registered more than once" and aborts.
    target_compile_options (cmaj_enzyme PRIVATE -w -fvisibility=hidden -fvisibility-inlines-hidden)
    set_target_properties (cmaj_enzyme PROPERTIES POSITION_INDEPENDENT_CODE ON FOLDER "Enzyme")
    target_include_directories (cmaj_enzyme PRIVATE ${ENZYME_SRC_DIR} ${ENZYME_GEN_DIR} ${ENZYME_GEN_DIR}/include ${LLVM_INCLUDE})
    target_include_directories (cmaj_enzyme INTERFACE ${ENZYME_ROOT})   # "Enzyme/CApi.h" for the back-end
    target_compile_definitions (cmaj_enzyme PRIVATE
        ENZYME_VERSION_MAJOR=0 ENZYME_VERSION_MINOR=0 ENZYME_VERSION_PATCH=303
        __STDC_CONSTANT_MACROS __STDC_FORMAT_MACROS __STDC_LIMIT_MACROS)
endfunction()
