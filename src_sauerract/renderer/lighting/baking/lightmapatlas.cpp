// Altered from Sauerbraten src/engine/lightmap.cpp (PackNode::insert and insertlightmap).
// The original source license is reproduced in sauerbraten-license.txt.
#include "lightmapinternal.h"

#include <algorithm>
#include <memory>

namespace renderer::lighting::baking
{
    namespace
    {
        struct PackNode
        {
            LightmapRect rect;
            int available;
            std::unique_ptr<PackNode> first, second;

            explicit PackNode(const LightmapRect &bounds) : rect(bounds), available(min(bounds.w, bounds.h)) {}

            bool insert(LightmapRect &placed)
            {
                if(available < min(placed.w, placed.h) || rect.w < placed.w || rect.h < placed.h) return false;
                if(!first)
                {
                    if(rect.w == placed.w && rect.h == placed.h)
                    {
                        placed = rect;
                        available = 0;
                        return true;
                    }
                    if(rect.w - placed.w > rect.h - placed.h)
                    {
                        first = std::make_unique<PackNode>(LightmapRect{ rect.x, rect.y, placed.w, rect.h });
                        second = std::make_unique<PackNode>(LightmapRect{ rect.x + placed.w, rect.y, rect.w - placed.w, rect.h });
                    }
                    else
                    {
                        first = std::make_unique<PackNode>(LightmapRect{ rect.x, rect.y, rect.w, placed.h });
                        second = std::make_unique<PackNode>(LightmapRect{ rect.x, rect.y + placed.h, rect.w, rect.h - placed.h });
                    }
                }
                const bool inserted = first->insert(placed) || second->insert(placed);
                available = max(first->available, second->available);
                if(!available)
                {
                    first.reset();
                    second.reset();
                }
                return inserted;
            }
        };
    }

    void packlightmaps(LightmapLayout &layout)
    {
        LightmapProfile timer(profiling::LIGHTMAP_PACK);
        std::vector<uint> order;
        order.reserve(layout.charts.size());
        for(uint i = 0; i < layout.charts.size(); ++i)
        {
            LightmapChart &chart = layout.charts[i];
            chart.atlas = { 0, 0, chart.samples.w + 2*layout.padding, chart.samples.h + 2*layout.padding };
            order.push_back(i);
        }
        std::sort(order.begin(), order.end(), [&](uint a, uint b)
        {
            const LightmapRect &left = layout.charts[a].atlas, &right = layout.charts[b].atlas;
            const int longest = max(left.w, left.h), other = max(right.w, right.h);
            if(longest != other) return longest > other;
            const int area = left.w*left.h, otherarea = right.w*right.h;
            return area == otherarea ? a < b : area > otherarea;
        });

        std::vector<PackNode> roots;
        for(uint id : order)
        {
            LightmapChart &chart = layout.charts[id];
            uint page = 0;
            for(; page < roots.size(); ++page) if(roots[page].insert(chart.atlas)) break;
            if(page == roots.size())
            {
                roots.emplace_back(LightmapRect{ 0, 0, layout.size, layout.size }).insert(chart.atlas);
                layout.pages.emplace_back();
            }
            chart.page = page;
        }
    }
}
