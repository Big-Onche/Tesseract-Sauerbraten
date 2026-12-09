#include "lightmapinternal.h"

#include <cfloat>

namespace renderer::lighting::baking
{
    vec unpackworlddirection(const bvec4 &packed)
    {
        // Match the normalized GL_BYTE vertex attributes in renderva and the world shaders.
        vec direction;
        loopi(3)
        {
            const int component = packed.v[i];
            direction[i] = max((component < 128 ? component : component - 256)/127.0f, -1.0f);
        }
        return direction;
    }

    LightmapReceiver lightmapreceiver(const LightmapTriangle &triangle, uint id, const vec2 &weights)
    {
        const vertex *vertices = triangle.array->vdata;
        const vertex &a = vertices[triangle.index[0]], &b = vertices[triangle.index[1]], &c = vertices[triangle.index[2]];
        const double u = clamp(double(weights.x), 0.0, 1.0), v = clamp(double(weights.y), 0.0, 1.0 - u), w = 1.0 - u - v;
        double ab[3], ac[3];
        LightmapReceiver receiver;
        loopi(3)
        {
            ab[i] = double(b.pos[i]) - a.pos[i];
            ac[i] = double(c.pos[i]) - a.pos[i];
            const double du = ab[i]*u, dv = ac[i]*v;
            const double position = double(a.pos[i]) + (du + dv);
            receiver.position[i] = float(position);
            // Bound reconstruction and float storage error. The shared GPU offset also accounts for traversal arithmetic.
            receiver.positionerror[i] = float(fabs(double(receiver.position[i]) - position) +
                                              4*DBL_EPSILON*(fabs(double(a.pos[i])) + fabs(du) + fabs(dv)));
        }
        receiver.geometric = vec(float(ab[1]*ac[2] - ab[2]*ac[1]), float(ab[2]*ac[0] - ab[0]*ac[2]),
                                 float(ab[0]*ac[1] - ab[1]*ac[0])).safenormalize();
        const vec an = unpackworlddirection(a.norm), bn = unpackworlddirection(b.norm), cn = unpackworlddirection(c.norm);
        receiver.shading = vec(an).mul(float(w)).add(vec(bn).mul(float(u))).add(vec(cn).mul(float(v))).safenormalize();
        // Keep the interpolated normal available for inspection even if the frame is unusable for transport.
        receiver.sampling = receiver.shading.dot(receiver.geometric) > 0.0f ? receiver.shading : receiver.geometric;
        receiver.materialuv = vec2(float(a.tc.x*w + b.tc.x*u + c.tc.x*v), float(a.tc.y*w + b.tc.y*u + c.tc.y*v));
        receiver.tangent = unpackworlddirection(a.tangent).mul(float(w)).add(unpackworlddirection(b.tangent).mul(float(u)))
                               .add(unpackworlddirection(c.tangent).mul(float(v))).project(receiver.shading).safenormalize();
        const int ta = a.tangent.w < 128 ? 1 : -1, tb = b.tangent.w < 128 ? 1 : -1, tc = c.tangent.w < 128 ? 1 : -1;
        receiver.tangenthandedness = ta*w + tb*u + tc*v < 0 ? -1.0f : 1.0f;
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
