#pragma once
#include "oit_common.slang"

struct OitSortedNodes
{
    uint indices[MAX_OIT_NODES_PER_PIXEL];
    uint count;
};

OitSortedNodes SelectNearestOitNodes(uint current, uint capacity, bool includeDisplayOverlays,
                                   uint sampleFlags = 0u)
{
    OitSortedNodes selected;
    selected.count = 0u;
    // A valid list has at most one entry per allocated index. Walk the full
    // list so allocation order cannot hide a nearer eligible fragment.
    [loop] for (uint visited = 0u; current < capacity && visited < capacity; ++visited)
    {
        uint index = current;
        TransparentNode node = OIT_SELECTION_NODES[index];
        current = node.next;
        if ((node.flags & OIT_NODE_SAMPLE_MASK) != sampleFlags ||
            (!includeDisplayOverlays && (node.flags & OIT_NODE_DISPLAY_OVERLAY) != 0u))
            continue;

        uint insertAt = selected.count;
        if (selected.count == MAX_OIT_NODES_PER_PIXEL)
        {
            --insertAt;
            TransparentNode farthest = OIT_SELECTION_NODES[selected.indices[insertAt]];
            if (!OitNodePrecedes(node, farthest))
                continue;
        }

        [loop] while (insertAt > 0u)
        {
            uint previousIndex = selected.indices[insertAt - 1u];
            if (!OitNodePrecedes(node, OIT_SELECTION_NODES[previousIndex]))
                break;
            selected.indices[insertAt] = previousIndex;
            --insertAt;
        }
        selected.indices[insertAt] = index;
        selected.count = min(selected.count + 1u, MAX_OIT_NODES_PER_PIXEL);
    }
    return selected;
}
