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

#include <set>

namespace cmaj
{

//==============================================================================
struct GraphConnectivityModel
{
    GraphConnectivityModel() = default;

    GraphConnectivityModel (const AST::Graph& graph)
    {
        for (auto& node : graph.nodes)
            addNode (AST::castToRefSkippingReferences<AST::GraphNode> (node));

        graph.visitConnections ([&] (const AST::Connection& connection)
        {
            addConnection (connection);
        });

        for (auto& n : nodes)
            if (n.isDirectlyConnectedToOutput)
                n.setIndirectConnectionFlag();
    }

    static AST::ObjectRefVector<const AST::EndpointInstance> getUsedEndpointInstances (AST::ValueBase& source)
    {
        AST::ObjectRefVector<const AST::EndpointInstance> endpointInstances;

        source.visitObjectsInScope ([&] (const AST::Object& o)
        {
            if (auto r = o.getAsReadFromEndpoint())
            {
                endpointInstances.push_back (*AST::castToSkippingReferences<AST::EndpointInstance> (r->endpointInstance));
            }
        });

        return endpointInstances;
    }

    //==============================================================================
    struct Node
    {
        struct Source
        {
            ptr<Node> node;
            const AST::Connection& connection;
            const AST::EndpointInstance& sourceEndpointInstance;
            const AST::EndpointInstance& destEndpointInstance;
        };

        const AST::GraphNode& node;
        choc::SmallVector<Source, 4> sources;
        bool isDirectlyConnectedToOutput = false, isIndirectlyConnnectedToOutput = false;

        enum class VisitState { notVisited, beingVisited, done };
        VisitState visitState = VisitState::notVisited;
        bool hasOwnDelay = false, hasLongestDelayFromSource = false;
        double ownDelay = 0, longestDelayFromSource = 0;

        AST::InterpolationTypeEnum::Enum inputInterpolationMode  = AST::InterpolationTypeEnum::Enum::none,
                                         outputInterpolationMode = AST::InterpolationTypeEnum::Enum::none;

        AST::InterpolationTypeEnum::Enum getInputInterpolationMode (bool isUpsampling) const
        {
            if (inputInterpolationMode == AST::InterpolationTypeEnum::Enum::none)
                return isUpsampling ? AST::InterpolationTypeEnum::Enum::sinc
                                    : AST::InterpolationTypeEnum::Enum::latch;

            return inputInterpolationMode;
        }

        AST::InterpolationTypeEnum::Enum getOutputInterpolationMode (bool isUpsampling) const
        {
            if (outputInterpolationMode == AST::InterpolationTypeEnum::Enum::none)
                return isUpsampling ? AST::InterpolationTypeEnum::Enum::sinc
                                    : AST::InterpolationTypeEnum::Enum::linear;

            return outputInterpolationMode;
        }

        /// The delay this node adds by itself. For a node that is a graph this means
        /// working out that graph's own latency, so it is done once per node.
        double getOwnDelay()
        {
            if (! hasOwnDelay)
            {
                ownDelay = node.getProcessorType()->getLatency() / node.getClockMultiplier();
                hasOwnDelay = true;
            }

            return ownDelay;
        }

        /// The longest delay along any chain of connections that ends at this node,
        /// for a graph with no feedback: each node's result is kept, so a node is
        /// worked out once however many paths lead to it.
        double getLongestDelayFromSource()
        {
            if (! hasLongestDelayFromSource)
            {
                double longest = 0;

                for (auto& source : sources)
                    if (source.node)
                        longest = std::max (longest, source.node->getLongestDelayFromSource());

                longestDelayFromSource = longest + getOwnDelay();
                hasLongestDelayFromSource = true;
            }

            return longestDelayFromSource;
        }

        /// The same for a graph that has feedback, where the answer is the longest
        /// route that passes no node twice and so depends on the route taken to get
        /// here: every route is followed.
        double getLongestDelayFromSourceOnAnyRoute (std::vector<const Node*>& visited)
        {
            if (std::find (visited.begin(), visited.end(), this) != visited.end())
                return 0;

            double longest = 0;
            visited.push_back (this);

            for (auto& source : sources)
                if (source.node)
                    longest = std::max (longest, source.node->getLongestDelayFromSourceOnAnyRoute (visited));

            visited.pop_back();

            return longest + getOwnDelay();
        }

        /// True if following the sources of this node leads back to a node that is
        /// still being followed.
        bool leadsBackToANodeBeingVisited()
        {
            if (visitState == VisitState::done)
                return false;

            if (visitState == VisitState::beingVisited)
                return true;

            visitState = VisitState::beingVisited;

            for (auto& source : sources)
                if (source.node && source.node->leadsBackToANodeBeingVisited())
                    return true;

            visitState = VisitState::done;
            return false;
        }

        void setIndirectConnectionFlag()
        {
            if (! isIndirectlyConnnectedToOutput)
            {
                isIndirectlyConnnectedToOutput = true;

                for (auto& s : sources)
                    if (s.node)
                        s.node->setIndirectConnectionFlag();
            }
        }
    };

    std::vector<Node> nodes;
    std::vector<Node::Source> outputs;

    //==============================================================================
    void addNode (const AST::GraphNode& node)
    {
        nodes.push_back ({ node });
    }

    void addConnection (const AST::Connection& c)
    {
        if (c.delayLength != nullptr)
            return;

        for (auto& source : c.sources)
        {
            if (auto conn = AST::castToSkippingReferences<AST::Connection> (source))
            {
                addConnection (*conn);
                continue;
            }

            AST::ObjectRefVector<const AST::EndpointInstance> sourceEndpoints;

            if (auto element = AST::castToSkippingReferences<AST::GetElement> (source))
            {
                if (auto value = AST::castToSkippingReferences<AST::ValueBase> (element->parent))
                    sourceEndpoints = getUsedEndpointInstances (*value);
                else
                    sourceEndpoints.push_back (*AST::castToSkippingReferences<AST::EndpointInstance> (element->parent));
            }
            else if (auto instance = AST::castToSkippingReferences<AST::EndpointInstance> (source))
            {
                sourceEndpoints.push_back (*instance);
            }
            else if (auto value = AST::castToSkippingReferences<AST::ValueBase> (source))
            {
                sourceEndpoints = getUsedEndpointInstances (*value);
            }

            for (auto sourceEndpoint : sourceEndpoints)
            {
                auto sourceNode = AST::castToSkippingReferences<AST::GraphNode> (sourceEndpoint->node);

                if (sourceNode == nullptr)
                    if (auto element = AST::castToSkippingReferences<AST::GetElement> (sourceEndpoint->node))
                        sourceNode = AST::castToSkippingReferences<AST::GraphNode> (element->parent);

                for (auto& dest : c.dests)
                {
                    ptr<AST::EndpointInstance>  destEndpoint;

                    if (auto element = AST::castToSkippingReferences<AST::GetElement> (dest))
                        destEndpoint = AST::castToSkippingReferences<AST::EndpointInstance> (element->parent);
                    else
                        destEndpoint = AST::castToSkippingReferences<AST::EndpointInstance> (dest);

                    auto destNode = AST::castToSkippingReferences<AST::GraphNode> (destEndpoint->node);

                    if (destNode == nullptr)
                        if (auto element = AST::castToSkippingReferences<AST::GetElement> (destEndpoint->node))
                            destNode = AST::castToSkippingReferences<AST::GraphNode> (element->parent);

                    addConnection (c, sourceNode, destNode, sourceEndpoint, *destEndpoint);
                }
            }
        }
    }

    void addConnection (const AST::Connection& c,
                        ptr<const AST::GraphNode> source,
                        ptr<const AST::GraphNode> dest,
                        const AST::EndpointInstance& sourceEndpointInstance,
                        const AST::EndpointInstance& destEndpointInstance)
    {
        if (dest != nullptr)
            getNode (dest).sources.push_back ({ findNode (source), c, sourceEndpointInstance, destEndpointInstance });
        else
            outputs.push_back ({ findNode (source), c, sourceEndpointInstance, destEndpointInstance });

        if (dest != nullptr)
            applyInterpolationMode (getNode (dest), c, true);

        if (source != nullptr)
        {
            auto& sourceNode = getNode (source);
            applyInterpolationMode (sourceNode, c, false);

            if (dest == nullptr)
                sourceNode.isDirectlyConnectedToOutput = true;
        }
    }

    void checkAndThrowErrorIfCycleFound() const
    {
        std::vector<VisitedNode> visited;
        visited.reserve (nodes.size());
        VisitedNodeSet knownToHaveNoCycle;

        for (auto& node : nodes)
        {
            followConnections ({}, node, {}, visited, knownToHaveNoCycle);
            CMAJ_ASSERT (visited.empty());
        }
    }

    /// The longest delay that the nodes add along any route to an output: the sum
    /// of the latencies of the nodes on it, where a route passes no node twice.
    double calculateTotalDelay()
    {
        // Only nodes that lead to an output can be on such a route. If none of
        // them adds a delay then every route adds up to nothing, whatever shape
        // the graph is (and most graphs are like this: few processors have a latency).
        bool anyNodeAddsDelay = false;

        for (auto& n : nodes)
            if (n.isIndirectlyConnnectedToOutput && n.getOwnDelay() != 0)
                anyNodeAddsDelay = true;

        if (! anyNodeAddsDelay)
            return 0;

        // By the time a graph is being prepared for code generation its delayed
        // connections are nodes like any other, so its feedback loops are in the model
        bool hasFeedback = false;

        for (auto& n : nodes)
            if (n.isDirectlyConnectedToOutput && n.leadsBackToANodeBeingVisited())
                hasFeedback = true;

        double longest = 0;
        std::vector<const Node*> visited;

        for (auto& n : nodes)
        {
            if (n.isDirectlyConnectedToOutput)
            {
                visited.clear();
                longest = std::max (longest, hasFeedback ? n.getLongestDelayFromSourceOnAnyRoute (visited)
                                                         : n.getLongestDelayFromSource());
            }
        }

        return longest;
    }

private:

    ptr<Node> findNode (ptr<const AST::GraphNode> node)
    {
        if (node)
            for (auto& n : nodes)
                if (std::addressof (n.node) == std::addressof (*node))
                    return n;

        return {};
    }

    Node& getNode (ptr<const AST::GraphNode> node)
    {
        auto n = findNode (node);
        CMAJ_ASSERT (n != nullptr);
        return *n;
    }

    struct VisitedNode
    {
        const Node* node;
        std::optional<int> element;

        bool operator== (const VisitedNode& other) const
        {
            return node == other.node && element == other.element;
        }

        bool operator< (const VisitedNode& other) const
        {
            return node != other.node ? std::less<const Node*>() (node, other.node)
                                      : element < other.element;
        }
    };

    using VisitedNodeSet = std::set<VisitedNode>;

    static std::optional<int> getElementIndex (const AST::EndpointInstance& endpointInstance)
    {
        if (auto index = endpointInstance.getNodeIndex())
            if (auto folded = AST::getAsFoldedConstant (*index))
                return folded->getAsInt32();

        return {};
    }

    static std::string getCycleNameList (const std::vector<VisitedNode>& cycle)
    {
        std::vector<std::string> names;

        for (auto& node : cycle)
        {
            auto name = std::string (node.node->node.getOriginalName());

            if (node.element)
                name += "[" + std::to_string (*node.element) + "]";

            names.push_back (name);
        }

        names.push_back (names.front());
        std::reverse (names.begin(), names.end());
        return choc::text::joinStrings (names, " -> ");
    }

    /// Follows the connections that lead to a node (or to one element of a node
    /// array), throwing an error if they lead back to it. `visited` is the route
    /// being followed; `knownToHaveNoCycle` holds everything whose sources have
    /// already been followed to their ends, so that nothing is followed twice:
    /// without it a graph is walked once per path through it.
    static void followConnections (ptr<const AST::Connection> connection, const Node& node,
                                   std::optional<int> element, std::vector<VisitedNode>& visited,
                                   VisitedNodeSet& knownToHaveNoCycle)
    {
        VisitedNode state { std::addressof (node), element };

        if (knownToHaveNoCycle.find (state) != knownToHaveNoCycle.end())
            return;

        auto existing = std::find (visited.begin(), visited.end(), state);

        if (existing != visited.end())
            throwError (*connection, Errors::feedbackInGraph (getCycleNameList (std::vector<VisitedNode> (existing, visited.end()))));

        visited.push_back (state);

        for (auto& source : node.sources)
        {
            if (source.node)
            {
                auto destElement = getElementIndex (source.destEndpointInstance);

                if (element && destElement && *element != *destElement)
                    continue;

                followConnections (source.connection, *source.node,
                                   getElementIndex (source.sourceEndpointInstance), visited, knownToHaveNoCycle);
            }
        }

        visited.pop_back();
        knownToHaveNoCycle.insert (state);
    }

    static void applyInterpolationMode (Node& node, const AST::Connection& connection, bool isInput)
    {
        auto& currentMode = isInput ? node.inputInterpolationMode : node.outputInterpolationMode;
        auto newMode = connection.interpolation.get();

        if (newMode == AST::InterpolationTypeEnum::Enum::none)
            return;

        if (currentMode == AST::InterpolationTypeEnum::Enum::none)
        {
            currentMode = newMode;
            return;
        }

        auto isSpecificInterpolationMode = [] (auto mode)
        {
            return mode == AST::InterpolationTypeEnum::Enum::latch
                || mode == AST::InterpolationTypeEnum::Enum::linear
                || mode == AST::InterpolationTypeEnum::Enum::sinc;
        };

        if (isSpecificInterpolationMode (currentMode) || isSpecificInterpolationMode (newMode))
        {
            if (currentMode != newMode)
                throwError (connection, isInput ? Errors::incompatibleInputInterpolationTypes (node.node.getName())
                                                : Errors::incompatibleOutputInterpolationTypes (node.node.getName()));
        }
        else
        {
            if (newMode == AST::InterpolationTypeEnum::Enum::best)
                currentMode = newMode;
        }
    }
};

inline double AST::Graph::getLatency() const
{
    return GraphConnectivityModel (*this).calculateTotalDelay();
}


}
