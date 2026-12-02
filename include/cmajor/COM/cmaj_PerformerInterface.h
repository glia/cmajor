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

#include "cmaj_ProgramInterface.h"
#include "cmaj_Result.h"

#ifdef __clang__
 #pragma clang diagnostic push
 #pragma clang diagnostic ignored "-Wnon-virtual-dtor" // COM objects can't have a virtual destructor
#elif __GNUC__
 #pragma GCC diagnostic push
 #pragma GCC diagnostic ignored "-Wnon-virtual-dtor" // COM objects can't have a virtual destructor
#endif

namespace cmaj
{

//==============================================================================
/// An endpoint handle is an ID provided by a performer to identify one of
/// its endpoints - see PerformerInterface::getEndpointHandle()
using EndpointHandle = uint32_t;


//==============================================================================
/** This is the basic COM API class for a performer.

    Note that the cmaj::Performer class provides a much nicer-to-use wrapper
    around this class, to avoid you needing to understand all the COM nastiness!

    PerformerInterface objects are created by an EngineInterface (or the cmaj::Engine
    helper class), and they are a fully linked, stateful, ready to render instance
    of a program.
*/
struct PerformerInterface   : public choc::com::Object
{
    PerformerInterface() = default;

    //==============================================================================
    /// Sets the number of frames which should be rendered during each subsequent call to advance().
    ///
    /// To use a performer, the caller must repeatedly:
    ///   - call setBlockSize() to specify the size of block to render (if the size hasn't changed
    ///     since the last call to setBlockSize() then there's no need to call it again)
    ///   - pass appropriately-sized chunks of data and event values to any input endpoints
    ///     that will need it to process the block
    ///   - call advance() to perform the rendering
    ///   - empty any outgoing events or stream data from any output endpoints
    ///
    virtual Result setBlockSize (uint32_t numFramesForNextBlock) = 0;

    /// Provides a block of frames to an input stream endpoint.
    /// This function must only be called on the rendering thread, as part of the preparations for
    /// a call to advance().
    /// You should call this function for each input stream endpoint, to provide the chunk of data that
    /// it will use in the next advance() call. The number of frames provided must be the same as the
    /// size set by the last call to setBlockSize().
    /// The handle must have been obtained by calling getEndpointHandle() before the program is linked.
    /// It should only be called once before each advance() call.
    virtual Result setInputFrames (EndpointHandle, const void* frameData, uint32_t numFrames) = 0;

    /// Sets the current value for a latching input value endpoint.
    /// Before calling advance(), this can optionally be called for a value input to change its value.
    /// The handle must have been obtained by calling getEndpointHandle() before the program is linked.
    /// It should only be called once for each stream within the same advance call.
    virtual Result setInputValue (EndpointHandle, const void* valueData, uint32_t numFramesToReachValue) = 0;

    /// Adds an event to the queue for an input event endpoint.
    /// This function must only be called on the rendering thread, as part of the preparations for
    /// a call to advance().
    /// It can be called multiple times if needed to dispatch a sequence of event handler callbacks.
    /// Depending on the back-end implementation, these may either be invoked synchronously during this
    /// call, or they may be queued and invoked at the start of the next advance() call.
    /// The handle must have been obtained by calling getEndpointHandle() before the program is linked.
    /// If the endpoint is an event that supports multiple types, the typeIndex selects the one to use
    /// (just set it to 0 for endpoints with only one type).
    virtual Result addInputEvent (EndpointHandle, uint32_t typeIndex, const void* eventData) = 0;

    /// Fetches the data for the current value of an output stream or value endpoint.
    /// This function must only be called on the rendering thread, after a call to advance().
    /// The handle must have been obtained by calling getEndpointHandle() before the program is linked.
    /// After calling advance(), this can be called to retrieve the value or frame data for the given endpoint.
    /// The data pointer and size returned point to a chunk of choc::value::ValueView data, whose type
    /// the caller should know in advance by getting the endpoint's details.
    /// The pointer that is returned will become invalid as soon as another method is called on the performer.
    virtual Result copyOutputValue (EndpointHandle, void* dest) = 0;

    /// Copies out the data from an output stream endpoint.
    /// This function must only be called on the rendering thread, after a call to advance().
    /// The handle must have been obtained by calling getEndpointHandle() before the program is linked.
    /// After calling advance(), this can be called to retrieve the value or frame data for the given endpoint.
    /// The pointer provided will have a chunk of choc::value::ValueView data written to it, whose type
    /// the caller should know in advance by getting the endpoint's details.
    virtual Result copyOutputFrames (EndpointHandle, void* dest, uint32_t numFramesToCopy) = 0;

    /// A user-callback function that is passed to iterateOutputEvents().
    /// The frameOffset is an index into the block that was last rendered during the advance() call.
    /// If this returns true, then iteration will continue. If false, then iteration will stop.
    using HandleOutputEventCallback = bool(*)(void* context, EndpointHandle, uint32_t dataTypeIndex,
                                              uint32_t frameOffset, const void* valueData, uint32_t valueDataSize);

    /// Iterates the events that were pushed into an output event stream during the last advance() call.
    /// This function must only be called on the rendering thread, after a call to advance().
    /// The handle must have been obtained by calling getEndpointHandle() before the program is linked.
    /// After calling advance(), this can be called to fetch events that were sent to the given endpoint.
    virtual Result iterateOutputEvents (EndpointHandle, void* context, HandleOutputEventCallback) = 0;

    /// Resets the processor.
    /// Returns the processor to the state it was in before it processed any frames.
    virtual Result reset() = 0;

    /// Renders the next block.
    /// The number of frames rendered will be the number that was last specified by a call to setBlockSize().
    virtual Result advance() = 0;

    /// Retrieves the string from a handle used in the current program, or nullptr if not found.
    virtual const char* getStringForHandle (uint32_t handle, size_t& stringLength) = 0;

    /// Returns the total number of over- and under-runs that have happened since the program was linked.
    /// These occur when the caller fails to fully empty or fill the input and output endpoint streams
    /// between calls to advance().
    virtual uint32_t getXRuns() = 0;

    /// Returns the maximum number of frames that may be set as the block size in a call to setBlockSize().
    virtual uint32_t getMaximumBlockSize() = 0;

    /// Returns the maximum number of events that can be sent per block.
    virtual uint32_t getEventBufferSize() = 0;

    /// Returns the performer's internal latency in frames
    virtual double getLatency() = 0;

    /// If there has been a runtime error, this returns the message, or nullptr if there isn't one.
    virtual const char* getRuntimeError() = 0;

    /// Returns the size in bytes of the performer's internal state.
    /// This can be used to allocate a buffer for getState()/restoreState().
    /// Returns 0 if state snapshots are not supported by this backend.
    virtual uint32_t getStateSize() { return 0; }

    /// Copies the performer's current internal state into the given buffer.
    /// The buffer must be at least getStateSize() bytes. This captures all
    /// processor variables, parameters, and internal state.
    /// Only valid between performers created from the same linked program.
    virtual void getState (void* /*destBuffer*/, uint32_t /*bufferSize*/) {}

    /// Restores a previously captured state snapshot into this performer.
    /// The buffer must have been captured from a performer created from the
    /// same linked program (same Engine::link() output). Passing a snapshot
    /// from a different program results in undefined behaviour.
    virtual void restoreState (const void* /*srcBuffer*/, uint32_t /*bufferSize*/) {}

    //==============================================================================
    /// Forward-mode derivatives ("tangents"). A program linked with
    /// BuildSettings::setTangentWidth (N), on a back-end that supports it (the LLVM
    /// JIT, through Enzyme), carries N tangent lanes next to its own state: lane i
    /// holds d(every state variable)/d(seed_i) and d(every output)/d(seed_i), where
    /// seed_i is whatever the host added to the lane with seedTangent(). The lanes
    /// advance together with the program and are propagated through its own
    /// arithmetic across frames, so a lane seeded on a parameter carries the exact
    /// sensitivity of the running program to that parameter.
    /// Returns 0 when the program has no tangent lanes.
    virtual uint32_t getTangentWidth() { return 0; }

    /// Zeroes every tangent lane (state and outputs). Call this at the start of a
    /// training window, before seeding.
    virtual Result clearTangents() { return Result::TangentsNotAvailable; }

    /// Adds `value` to the tangent of an input value endpoint in the given lane.
    /// Seeding lane i with 1.0 on parameter p makes lane i carry d(...)/dp. The
    /// endpoint must be a float32 or float64 input value endpoint. The program's
    /// own state is not touched; the seed is delivered by the next
    /// advanceWithTangents(), so seeding, setting values and restoring a state
    /// snapshot may come in any order before it.
    virtual Result seedTangent (uint32_t /*lane*/, EndpointHandle, double /*value*/) { return Result::TangentsNotAvailable; }

    /// Renders the next block as advance() does, and advances every tangent lane
    /// alongside it. Costs roughly (1 + width) times advance().
    ///
    /// An endpoint seeded since the last call presents a changed value on the
    /// first frame, so that the seed reaches the nodes of a graph and any
    /// coefficient the program caches behind a "has the knob moved?" test: if
    /// the host has not moved the knob itself, it is sent to a neighbouring
    /// float (one unit in the last place, towards the inside of the endpoint's
    /// declared range when it sits at an edge), and back to the host's own bits
    /// by the next seed. A knob at zero, a non-finite one and one annotated as
    /// a choice (discrete, boolean, a text list) are not moved.
    ///
    /// Event handlers called by the host (addInputEvent) run on the program
    /// alone: state they overwrite keeps the tangent it had. reset() clears the
    /// lanes and any seed not yet delivered. See docs/features/Tangent-Lanes.md.
    virtual Result advanceWithTangents() { return Result::TangentsNotAvailable; }

    /// Copies the tangent of an output stream endpoint for the given lane, in the
    /// same layout copyOutputFrames() uses. Only valid after advanceWithTangents().
    virtual Result copyTangentOutputFrames (uint32_t /*lane*/, EndpointHandle, void* /*dest*/, uint32_t /*numFramesToCopy*/) { return Result::TangentsNotAvailable; }
};

using PerformerPtr = choc::com::Ptr<PerformerInterface>;

} // namespace cmaj

#ifdef __clang__
 #pragma clang diagnostic pop
#elif __GNUC__
 #pragma GCC diagnostic pop
#endif
