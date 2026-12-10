#include "lightmapinternal.h"

#include <array>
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
        }
        const vec area(float(ab[1]*ac[2] - ab[2]*ac[1]), float(ab[2]*ac[0] - ab[0]*ac[2]), float(ab[0]*ac[1] - ab[1]*ac[0]));
        receiver.geometric = vec(area).safenormalize();
        double launch[3] = { w, u, v };
        const float area2 = area.squaredlen();
        if(area2 > 0.0f)
        {
            const vec position = vec(a.pos).add(vec(b.pos).sub(a.pos).mul(float(u))).add(vec(c.pos).sub(a.pos).mul(float(v)));
            // Reserve enough in-plane clearance for position storage and the shared GPU offset's rounding.
            const vec rounding = vec(position).abs().mul(2*FLT_EPSILON).max(vec(1e-6f));
            const vec edges[] = { vec(c.pos).sub(b.pos), vec(a.pos).sub(c.pos), vec(b.pos).sub(a.pos) };
            double margin[3], total = 0, spare = 0;
            bool needsinset = false;
            loopi(3)
            {
                margin[i] = vec().cross(area, edges[i]).abs().dot(rounding)/area2;
                total += margin[i];
                spare += max(launch[i] - margin[i], 0.0);
                needsinset |= launch[i] < margin[i];
            }
            if(needsinset && total < 0.25)
            {
                // Keep the displacement within floating-point precision, even on a very skinny triangle.
                double interior[3];
                loopi(3) interior[i] = margin[i] + max(launch[i] - margin[i], 0.0)*(1.0 - total)/spare;
                const double du = interior[1] - u, dv = interior[2] - v;
                bool withinerror = true;
                loopi(3) withinerror &= fabs(ab[i]*du + ac[i]*dv) <= 4*rounding[i];
                if(withinerror) loopi(3) launch[i] = interior[i];
            }
        }
        loopi(3)
        {
            const double du = ab[i]*launch[1], dv = ac[i]*launch[2];
            const double position = double(a.pos[i]) + (du + dv);
            receiver.position[i] = float(position);
            // Bound reconstruction and float storage error. The shared GPU offset also accounts for traversal arithmetic.
            receiver.positionerror[i] = float(fabs(double(receiver.position[i]) - position) +
                                              4*DBL_EPSILON*(fabs(double(a.pos[i])) + fabs(du) + fabs(dv)));
        }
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

    bool lightmapinvalidorigin(const LightmapTriangle &triangle, const LightmapReceiver &receiver)
    {
        const vec &normal = receiver.geometric;
        const vertex *v = triangle.array->vdata;
        loopi(3)
        {
            const vec &a = v[triangle.index[i]].pos, &b = v[triangle.index[(i + 1)%3]].pos;
            const vec inward = vec().cross(normal, vec(b).sub(a));
            const vec relative = vec(receiver.position).sub(a);
            const vec error = vec(receiver.positionerror).add(vec(relative).abs().mul(4*FLT_EPSILON));
            if(relative.dot(inward) < -vec(inward).abs().dot(error)) return true;
        }

        // Mirror the launch offset for the octree test. The actual ray uses physicalOffsetOrigin in GLSL.
        const vec error = vec(receiver.position).abs().mul(1.78814e-7f).max(vec(1e-6f)).add(receiver.positionerror);
        vec origin = vec(receiver.position).add(vec(normal).mul(error.dot(vec(normal).abs())));
        loopi(3) if(normal[i] != 0) origin[i] = std::nextafter(origin[i], normal[i] > 0 ? FLT_MAX : -FLT_MAX);
        if(!worldroot || !insideworld(origin)) return false;
        ivec cubeorigin;
        int size;
        const cube &cell = lookupcube(ivec(origin), 0, cubeorigin, size);
        if(isempty(cell) || (cell.material & MAT_ALPHA)) return false;
        clipplanes bounds;
        genclipbounds(cell, cubeorigin, size, bounds);
        const vec delta = vec(origin).sub(bounds.o).abs();
        loopi(3) if(!(delta[i] + error[i] < bounds.r[i])) return false;
        if(isentirelysolid(cell)) return true;
        loopi(6)
        {
            plane planes[2];
            const int count = genclipplane(cell, i, bounds.v, planes);
            loopj(count) if(planes[j].dist(origin) >= -error.dot(vec(planes[j]).abs())) return false;
        }
        return true;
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

        bool containscenter(const LightmapPolygon &triangle, const LightmapPoint &point, double clearance = 1.0/64.0)
        {
            // A chart basis can place an authored edge a few ULPs away from a grid center.
            // Use the covered footprint when the center would sample a grazing point on that edge.
            loopi(3)
            {
                const LightmapPoint &a = triangle.points[i], &b = triangle.points[(i + 1)%3];
                const double dx = b.x - a.x, dy = b.y - a.y;
                if(dx*(point.y - a.y) - dy*(point.x - a.x) <= clearance*(fabs(dx) + fabs(dy))) return false;
            }
            return true;
        }

        constexpr int strataside = 4, numstrata = strataside*strataside;
        constexpr double stratumsize = 1.0/strataside;

        LightmapPoint stratumorigin(int x, int y, int stratum)
        {
            return { x + stratumsize*(stratum%strataside), y + stratumsize*(stratum/strataside) };
        }
    }

    void lightmapdilation(const LightmapLayout &layout, const LightmapChart &chart, std::vector<int> &sources)
    {
        const int width = chart.atlas.w, height = chart.atlas.h;
        sources.assign(width*height, -1);
        for(size_t i = 0; i < chart.texels; ++i)
        {
            const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
            sources[texel.y*width + texel.x] = int(i);
        }
        if(!layout.padding || !chart.texels) return;

        // Find the closest original donor, including the corners of the square filter guard.
        // Padding is never a donor and every lookup stays within the owning chart.
        const int radius = layout.padding;
        std::vector<int> rowdonors(sources.size(), -1);
        for(int y = 0; y < height; ++y)
        {
            const int row = y*width;
            int donor = -1;
            for(int x = 0; x < width; ++x)
            {
                if(sources[row + x] >= 0) donor = x;
                if(donor >= 0 && x - donor <= radius) rowdonors[row + x] = donor;
            }
            donor = -1;
            for(int x = width - 1; x >= 0; --x)
            {
                if(sources[row + x] >= 0) donor = x;
                int &closest = rowdonors[row + x];
                if(donor >= 0 && donor - x <= radius && (closest < 0 || donor - x < x - closest)) closest = donor;
            }
        }
        for(int y = 0; y < height; ++y) for(int x = 0; x < width; ++x)
        {
            int &source = sources[y*width + x];
            if(source >= 0) continue;
            int best = 2*radius*radius + 1;
            for(int row = max(0, y - radius); row <= min(height - 1, y + radius); ++row)
            {
                const int donor = rowdonors[row*width + x];
                if(donor < 0) continue;
                const int dx = donor - x, dy = row - y, distance = dx*dx + dy*dy;
                if(distance >= best) continue;
                best = distance;
                source = sources[row*width + donor];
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
        struct Stratum
        {
            Coverage receiver;
            double area = 0;
        };
        struct Cell
        {
            Coverage receiver;
            std::array<Stratum, numstrata> strata;
            bool full = false;
        };
        std::vector<Cell> cells;
        for(LightmapChart &chart : layout.charts)
        {
            const LightmapRect &bounds = chart.samples;
            cells.assign(size_t(bounds.w)*bounds.h, Cell{});
            for(uint ref = chart.firsttriangle; ref < chart.firsttriangle + chart.triangles; ++ref)
            {
                const uint id = layout.charttriangles[ref];
                LightmapTriangle &triangle = layout.triangles[id];
                const LightmapPolygon &projection = layout.projections[id];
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
                        Cell &cell = cells[(y - bounds.y)*bounds.w + x - bounds.x];
                        const LightmapPoint center = { x + 0.5, y + 0.5 };
                        Coverage &receiver = cell.receiver;
                        if(containscenter(projection, center))
                        {
                            if(!receiver.centered) receiver = { 2, id, center, true };
                            if(!cell.full && containscenter(projection, { double(x), double(y) }, 0) &&
                               containscenter(projection, { double(x + 1), double(y) }, 0) &&
                               containscenter(projection, { double(x), double(y + 1) }, 0) &&
                               containscenter(projection, { double(x + 1), double(y + 1) }, 0))
                            {
                                receiver = { 2, id, center, true };
                                cell.full = true;
                            }
                        }
                        else
                        {
                            const LightmapPolygon covered = cliplightmap(projection, { x, y, 1, 1 });
                            const double area = lightmaparea(covered);
                            if(area <= 0) continue;
                            if(!receiver.centered && area > receiver.area) receiver = { area, id, interior(covered) };
                        }
                        ++triangle.coveredtexels;
                        if(cell.full) continue;
                        // Clip each stratum independently so split triangles can contribute across the footprint.
                        loopk(numstrata)
                        {
                            const LightmapPoint lo = stratumorigin(x, y, k), hi = { lo.x + stratumsize, lo.y + stratumsize };
                            const LightmapPolygon covered = cliplightmap(projection, lo, hi);
                            const double area = lightmaparea(covered);
                            if(area <= 0) continue;
                            Stratum &stratum = cell.strata[k];
                            stratum.area += area;
                            if(area > stratum.receiver.area) stratum.receiver = { area, id, interior(covered) };
                        }
                    }
                }
            }

            chart.firsttexel = layout.texels.size();
            for(size_t i = 0; i < cells.size(); ++i)
            {
                const Coverage &cell = cells[i].receiver;
                if(cell.area <= 0) continue;
                const int x = int(i%bounds.w), y = int(i/bounds.w);
                // Overlapping tile borders use the same receiver and sample stream.
                const uint seed = uint(x + bounds.x)*0x9e3779b1u ^ uint(y + bounds.y)*0x85ebca77u;
                const LightmapPolygon projection = layout.projections[cell.triangle];
                LightmapTriangle &source = layout.triangles[cell.triangle];
                vec2 weights = lightmapweights(projection, cell.point);
                if(lightmapinvalidorigin(source, lightmapreceiver(source, cell.triangle, weights)))
                {
                    const LightmapPolygon covered = cliplightmap(projection, { x + bounds.x, y + bounds.y, 1, 1 });
                    const LightmapPoint center = covered.count ? interior(covered) : cell.point;
                    // Retry only inside the same covered footprint and keep the closest acceptable point.
                    double best = 2;
                    for(int candidate = -1; candidate < covered.count; ++candidate)
                    {
                        const LightmapPoint &corner = candidate < 0 ? center : covered.points[candidate];
                        const LightmapPoint point = { 0.5*(center.x + corner.x), 0.5*(center.y + corner.y) };
                        const double dx = point.x - cell.point.x, dy = point.y - cell.point.y, distance = dx*dx + dy*dy;
                        if(distance >= best) continue;
                        const vec2 alternate = lightmapweights(projection, point);
                        if(lightmapinvalidorigin(source, lightmapreceiver(source, cell.triangle, alternate))) continue;
                        best = distance;
                        weights = alternate;
                    }
                }
                LightmapTexel texel = { ushort(x + layout.padding), ushort(y + layout.padding), weights, cell.triangle, seed };
                if(!cells[i].full)
                {
                    double total = 0;
                    for(const Stratum &stratum : cells[i].strata) total += stratum.area;
                    texel.firststratum = uint(layout.strata.size());
                    for(const Stratum &stratum : cells[i].strata)
                    {
                        if(stratum.area <= 0) continue;
                        const Coverage &sample = stratum.receiver;
                        layout.strata.push_back({ lightmapweights(layout.projections[sample.triangle], sample.point), sample.triangle,
                                                 float(stratum.area/total) });
                        ++texel.strata;
                    }
                }
                layout.texels.push_back(texel);
                ++source.receivertexels;
                layout.conservative += !cell.centered;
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

    LightmapStratum lightmapstratum(const LightmapLayout &layout, const LightmapChart &chart, const LightmapTexel &texel, double phase)
    {
        LightmapStratum receiver = { texel.weights, texel.triangle, 1.0f };
        if(texel.strata)
        {
            for(uint i = texel.firststratum; i < texel.firststratum + texel.strata; ++i)
            {
                const LightmapStratum &stratum = layout.strata[i];
                receiver = stratum;
                phase -= stratum.area;
                if(phase < 0) break;
            }
        }
        else
        {
            const LightmapPoint lo = stratumorigin(chart.samples.x + texel.x - layout.padding, chart.samples.y + texel.y - layout.padding,
                                                   int(numstrata*phase));
            const LightmapPoint point = { lo.x + 0.5*stratumsize, lo.y + 0.5*stratumsize };
            const LightmapPolygon &projection = layout.projections[texel.triangle];
            // A rounded-away footprint can retain its original conservative receiver.
            if(containscenter(projection, point, 0)) receiver.weights = lightmapweights(projection, point);
        }
        return receiver;
    }
}
