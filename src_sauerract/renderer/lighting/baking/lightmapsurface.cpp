#include "lightmapinternal.h"

#include <cfloat>

namespace renderer::lighting::baking
{
    namespace
    {
        bvec4 authoredframe(bvec4 frame)
        {
            frame.flip();
            return frame;
        }
    }

    LightmapReceiver lightmapreceiver(const LightmapTriangle &triangle, uint id, const vec2 &weights)
    {
        const vertex *vertices = triangle.array->vdata;
        const vertex &a = vertices[triangle.index[0]], &b = vertices[triangle.index[1]], &c = vertices[triangle.index[2]];
        const float u = weights.x, v = weights.y, w = max(0.0f, (1.0f - u) - v);
        const vec ab = vec(b.pos).sub(a.pos), ac = vec(c.pos).sub(a.pos);
        LightmapReceiver receiver;
        receiver.position = vec(a.pos).add(vec(ab).mul(u).add(vec(ac).mul(v)));
        receiver.positionerror = vec(a.pos).abs().add(vec(ab).abs().mul(u)).add(vec(ac).abs().mul(v)).mul(8*FLT_EPSILON);
        receiver.geometric = vec().cross(ab, ac).safenormalize();
        const vec an = authoredframe(a.norm).tonormal(), bn = authoredframe(b.norm).tonormal(), cn = authoredframe(c.norm).tonormal();
        receiver.shading = vec(an).mul(w).add(vec(bn).mul(u)).add(vec(cn).mul(v)).safenormalize();
        // Use the authored visible side for the ray offset and hemisphere.
        const vec authored = vec(an).add(bn).add(cn);
        if(authored.dot(receiver.geometric) < 0) receiver.geometric.neg();
        if(receiver.shading.dot(receiver.geometric) <= 0) receiver.shading = receiver.geometric;
        receiver.materialuv = vec2(a.tc.x*w + b.tc.x*u + c.tc.x*v, a.tc.y*w + b.tc.y*u + c.tc.y*v);
        const bvec4 ta = authoredframe(a.tangent), tb = authoredframe(b.tangent), tc = authoredframe(c.tangent);
        receiver.tangent = ta.tonormal().mul(w).add(tb.tonormal().mul(u)).add(tc.tonormal().mul(v)).project(receiver.shading).safenormalize();
        receiver.tangenthandedness = ta.w*w + tb.w*u + tc.w*v < 127.5f ? -1.0f : 1.0f;
        receiver.triangle = id;
        receiver.texture = triangle.texture;
        receiver.layertexture = triangle.layertexture;
        receiver.dimension = uchar(a.tc.z);
        return receiver;
    }

    namespace
    {
        // The clipped intersection is convex. The mean of its vertices stays on the authored triangle.
        LightmapPoint interior(const LightmapPolygon &polygon)
        {
            const LightmapPoint &origin = polygon.points[0];
            LightmapPoint sum = {};
            for(int i = 1; i < polygon.count; ++i)
            {
                sum.x += polygon.points[i].x - origin.x;
                sum.y += polygon.points[i].y - origin.y;
            }
            return { origin.x + sum.x/polygon.count, origin.y + sum.y/polygon.count };
        }

        bool contains(const LightmapPolygon &triangle, const LightmapPoint &point)
        {
            loopi(3)
            {
                const LightmapPoint &a = triangle.points[i], &b = triangle.points[(i + 1)%3];
                if((b.x - a.x)*(point.y - a.y) < (b.y - a.y)*(point.x - a.x)) return false;
            }
            return true;
        }
    }

    void lightmapdilation(const LightmapLayout &layout, const LightmapChart &chart, std::vector<int> &sources)
    {
        const int width = chart.atlas.w, height = chart.atlas.h;
        sources.assign(width*height, -1);
        std::vector<int> queue;
        if(layout.padding) queue.reserve(sources.size());
        for(size_t i = 0; i < chart.texels; ++i)
        {
            const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
            const int pixel = texel.y*width + texel.x;
            sources[pixel] = int(i);
            if(layout.padding) queue.push_back(pixel);
        }

        size_t first = 0;
        for(int distance = 0; distance < layout.padding && first < queue.size(); ++distance)
        {
            const size_t end = queue.size();
            for(; first < end; ++first)
            {
                const int pixel = queue[first], x = pixel%width, y = pixel/width;
                for(int row = max(0, y - 1); row <= min(height - 1, y + 1); ++row)
                    for(int col = max(0, x - 1); col <= min(width - 1, x + 1); ++col)
                    {
                        const int next = row*width + col;
                        if(sources[next] >= 0) continue;
                        sources[next] = sources[pixel];
                        queue.push_back(next);
                    }
            }
        }
    }

    void rasterlightmaps(LightmapLayout &layout)
    {
        LightmapProfile timer(profiling::LIGHTMAP_RASTER);
        std::vector<int> sources;
        struct Coverage
        {
            double area = 0;
            uint triangle = 0;
            LightmapPoint point = {};
            bool centered = false;
        };
        std::vector<Coverage> cells;
        for(LightmapChart &chart : layout.charts)
        {
            const LightmapRect &bounds = chart.samples;
            cells.assign(size_t(bounds.w)*bounds.h, Coverage{});
            for(uint ref = chart.firsttriangle; ref < chart.firsttriangle + chart.triangles; ++ref)
            {
                const uint id = layout.charttriangles[ref];
                const LightmapPolygon projection = layout.projections[id];
                for(int y = bounds.y; y < bounds.y + bounds.h; ++y)
                {
                    const LightmapPolygon row = cliplightmap(projection, { bounds.x, y, bounds.w, 1 });
                    if(lightmaparea(row) <= 0) continue;
                    double lo = bounds.x + bounds.w, hi = bounds.x;
                    loopi(row.count)
                    {
                        lo = min(lo, row.points[i].x);
                        hi = max(hi, row.points[i].x);
                    }
                    for(int x = max(bounds.x, int(floor(lo))); x < min(bounds.x + bounds.w, int(ceil(hi))); ++x)
                    {
                        Coverage &cell = cells[(y - bounds.y)*bounds.w + x - bounds.x];
                        if(cell.centered) continue;
                        const LightmapPoint center = { x + 0.5, y + 0.5 };
                        if(contains(projection, center)) cell = { 2, id, center, true };
                        else
                        {
                            const LightmapPolygon covered = cliplightmap(projection, { x, y, 1, 1 });
                            const double area = lightmaparea(covered);
                            if(area > cell.area) cell = { area, id, interior(covered) };
                        }
                    }
                }
            }

            chart.firsttexel = layout.texels.size();
            for(size_t i = 0; i < cells.size(); ++i)
            {
                const Coverage &cell = cells[i];
                if(cell.area <= 0) continue;
                const int x = int(i%bounds.w), y = int(i/bounds.w);
                // Overlapping tile borders use the same receiver and sample stream.
                const uint seed = uint(x + bounds.x)*0x9e3779b1u ^ uint(y + bounds.y)*0x85ebca77u;
                const LightmapPolygon projection = layout.projections[cell.triangle];
                layout.texels.push_back({ ushort(x + layout.padding), ushort(y + layout.padding), lightmapweights(projection, cell.point),
                                          cell.triangle, seed });
            }
            chart.texels = layout.texels.size() - chart.firsttexel;
            LightmapPage &page = layout.pages[chart.page];
            page.valid += chart.texels;
            if(layout.padding)
            {
                lightmapdilation(layout, chart, sources);
                for(int source : sources) if(source >= 0) ++page.padding;
                page.padding -= chart.texels;
            }
        }
    }
}
