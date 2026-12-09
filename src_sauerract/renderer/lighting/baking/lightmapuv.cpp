// Altered from Sauerbraten src/engine/lightmap.cpp (setupsurface).
// The original source license is reproduced in sauerbraten-license.txt.
#include "lightmapinternal.h"

#include <algorithm>
#include <array>
#include <map>
#include <numeric>

namespace renderer::lighting::baking
{
    namespace
    {
        LightmapPoint subtract(const LightmapPoint &a, const LightmapPoint &b)
        {
            return { a.x - b.x, a.y - b.y };
        }

        double cross(const LightmapPoint &a, const LightmapPoint &b)
        {
            return a.x*b.y - a.y*b.x;
        }

        double dot(const vec &a, const vec &b)
        {
            return double(a.x)*b.x + double(a.y)*b.y + double(a.z)*b.z;
        }

        LightmapPolygon clipedge(const LightmapPolygon &polygon, bool vertical, double edge, double direction)
        {
            LightmapPolygon clipped = {};
            if(!polygon.count) return clipped;
            auto distance = [&](const LightmapPoint &point)
            {
                return ((vertical ? point.x : point.y) - edge)*direction;
            };
            LightmapPoint previous = polygon.points[polygon.count - 1];
            double before = distance(previous);
            loopi(polygon.count)
            {
                const LightmapPoint &point = polygon.points[i];
                const double after = distance(point);
                if((before < 0) != (after < 0))
                {
                    const double fraction = before/(before - after);
                    LightmapPoint intersection = { previous.x + (point.x - previous.x)*fraction, previous.y + (point.y - previous.y)*fraction };
                    (vertical ? intersection.x : intersection.y) = edge;
                    clipped.points[clipped.count++] = intersection;
                }
                if(after >= 0) clipped.points[clipped.count++] = point;
                previous = point;
                before = after;
            }
            return clipped;
        }
        using GridVertex = std::array<int64_t, 3>;
        using PlaneKey = std::array<int64_t, 4>;

        GridVertex difference(const GridVertex &a, const GridVertex &b)
        {
            return { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
        }

        GridVertex cross(const GridVertex &a, const GridVertex &b)
        {
            return { a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0] };
        }

        void primitive(GridVertex &v)
        {
            const int64_t divisor = std::gcd(std::gcd(v[0], v[1]), v[2]);
            if(divisor) for(int64_t &component : v) component /= divisor;
        }

        bool authoredplane(const LightmapTriangle &triangle, GridVertex (&points)[3], PlaneKey &plane)
        {
            loopi(3)
            {
                const vec &pos = triangle.array->vdata[triangle.index[i]].pos;
                loopj(3)
                {
                    const double coordinate = double(pos[j])*8;
                    if(!(fabs(coordinate) <= (1 << 20)) || coordinate != floor(coordinate)) return false;
                    points[i][j] = int64_t(coordinate);
                }
            }
            GridVertex n = cross(difference(points[1], points[0]), difference(points[2], points[0]));
            primitive(n);
            if(n == GridVertex{}) return false;
            plane = { n[0], n[1], n[2], n[0]*points[0][0] + n[1]*points[0][1] + n[2]*points[0][2] };
            return true;
        }

        uint component(std::vector<uint> &parents, uint id)
        {
            while(id != parents[id])
            {
                parents[id] = parents[parents[id]];
                id = parents[id];
            }
            return id;
        }

        void joinsurfaces(LightmapLayout &layout)
        {
            using EdgeKey = std::tuple<PlaneKey, ushort, ushort, GridVertex, GridVertex>;
            struct Edge { int64_t begin, end; uint triangle; };
            std::map<EdgeKey, std::vector<Edge>> edges;
            std::vector<uint> parents(layout.triangles.size());
            std::iota(parents.begin(), parents.end(), 0u);
            for(uint id = 0; id < layout.triangles.size(); ++id)
            {
                const LightmapTriangle &triangle = layout.triangles[id];
                GridVertex points[3];
                PlaneKey plane;
                if(!authoredplane(triangle, points, plane)) continue;
                loopi(3)
                {
                    const GridVertex &a = points[i], &b = points[(i + 1)%3];
                    GridVertex direction = difference(b, a);
                    primitive(direction);
                    const int axis = direction[0] ? 0 : direction[1] ? 1 : 2;
                    if(direction[axis] < 0) for(int64_t &value : direction) value = -value;
                    edges[{ plane, triangle.texture, triangle.layertexture, direction, cross(direction, a) }].push_back(
                        { min(a[axis], b[axis]), max(a[axis], b[axis]), id });
                }
            }
            for(auto &entry : edges)
            {
                auto &segments = entry.second;
                std::sort(segments.begin(), segments.end(), [](const Edge &a, const Edge &b)
                {
                    return std::tie(a.begin, a.end, a.triangle) < std::tie(b.begin, b.end, b.triangle);
                });
                Edge span = segments.front();
                for(size_t i = 1; i < segments.size(); ++i)
                {
                    const Edge &edge = segments[i];
                    if(edge.begin < span.end)
                    {
                        const uint a = component(parents, edge.triangle), b = component(parents, span.triangle);
                        parents[max(a, b)] = min(a, b);
                        span.end = max(span.end, edge.end);
                    }
                    else span = edge;
                }
            }
            for(uint id = 0; id < layout.triangles.size(); ++id) layout.triangles[id].surface = component(parents, id);
        }
    }

    static LightmapPolygon triangleprojection(const LightmapTriangle &triangle, float density)
    {
        const vertex *vertices = triangle.array->vdata;
        const vec &origin = vertices[triangle.index[0]].pos;
        const vec edge = vec(vertices[triangle.index[2]].pos).sub(origin);
        const vec side = vec(vertices[triangle.index[1]].pos).sub(origin);
        const double length = sqrt(dot(edge, edge));
        if(!length) return {};
        const double nx = double(side.y)*edge.z - double(side.z)*edge.y,
                     ny = double(side.z)*edge.x - double(side.x)*edge.z,
                     nz = double(side.x)*edge.y - double(side.y)*edge.x;
        const double height = sqrt(nx*nx + ny*ny + nz*nz)/length;
        if(!height) return {};

        // Sauerbraten's diagonal-relative flattening and edge-aligned minimum-area rectangle.
        const LightmapPoint flat[] = { { 0, 0 }, { dot(side, edge)/length, -height }, { length, 0 } };
        LightmapPolygon best = {};
        double bestarea = 0;
        loopi(3)
        {
            const LightmapPoint axis = subtract(flat[(i + 1)%3], flat[i]);
            const double scale = 1/sqrt(axis.x*axis.x + axis.y*axis.y);
            LightmapPolygon candidate = {};
            double xmin = 0, xmax = 0, ymin = 0, ymax = 0;
            loopj(3)
            {
                const LightmapPoint offset = subtract(flat[j], flat[i]);
                const LightmapPoint point = { (offset.x*axis.x + offset.y*axis.y)*scale, cross(axis, offset)*scale };
                candidate.points[candidate.count++] = point;
                xmin = min(xmin, point.x);
                xmax = max(xmax, point.x);
                ymin = min(ymin, point.y);
                ymax = max(ymax, point.y);
            }
            const double area = (xmax - xmin)*(ymax - ymin);
            // Width and height can tie analytically. Keep the first basis in that case.
            if(best.count && area >= bestarea*(1 - 1e-12)) continue;
            bestarea = area;
            best = candidate;
            loopj(3) best.points[j] = { (best.points[j].x - xmin)/density, (best.points[j].y - ymin)/density };
        }
        return best;
    }

    LightmapPolygon cliplightmap(LightmapPolygon polygon, const LightmapRect &bounds)
    {
        polygon = clipedge(polygon, true, bounds.x, 1);
        polygon = clipedge(polygon, true, bounds.x + bounds.w, -1);
        polygon = clipedge(polygon, false, bounds.y, 1);
        return clipedge(polygon, false, bounds.y + bounds.h, -1);
    }

    double lightmaparea(const LightmapPolygon &polygon)
    {
        double area = 0;
        for(int i = 1; i + 1 < polygon.count; ++i)
            area += cross(subtract(polygon.points[i], polygon.points[0]), subtract(polygon.points[i + 1], polygon.points[0]));
        return area;
    }

    vec2 lightmapweights(const LightmapPolygon &triangle, const LightmapPoint &point, bool clampweights)
    {
        const LightmapPoint a = subtract(triangle.points[1], triangle.points[0]), b = subtract(triangle.points[2], triangle.points[0]),
                            p = subtract(point, triangle.points[0]);
        const double area = cross(a, b);
        if(!clampweights) return vec2(float(cross(p, b)/area), float(cross(a, p)/area));
        const float u = float(clamp(cross(p, b)/area, 0.0, 1.0));
        return vec2(u, clamp(float(cross(a, p)/area), 0.0f, 1.0f - u));
    }

    static LightmapPolygon lightmapprojection(const LightmapLayout &layout, uint id)
    {
        const LightmapTriangle &triangle = layout.triangles[id];
        GridVertex points[3];
        PlaneKey plane;
        if(!authoredplane(triangle, points, plane)) return triangleprojection(triangle, layout.density);

        // A common orthonormal basis and world-space origin for the entire plane.
        const vec n = vec(float(plane[0]), float(plane[1]), float(plane[2])).normalize();
        const vec axis = fabsf(n.z) > 0.75f ? vec(1, 0, 0) : vec(0, 0, 1);
        const vec u = vec(axis).project(n).normalize(), v = vec().cross(n, u);
        LightmapPolygon projection = {};
        for(uint index : triangle.index)
        {
            const vec &p = triangle.array->vdata[index].pos;
            projection.points[projection.count++] = { dot(p, u)/layout.density, dot(p, v)/layout.density };
        }
        return projection;
    }

    void projectlightmaps(LightmapLayout &layout)
    {
        LightmapProfile timer(profiling::LIGHTMAP_UV);
        joinsurfaces(layout);
        layout.projections.reserve(layout.triangles.size());
        for(uint id = 0; id < layout.triangles.size(); ++id) layout.projections.push_back(lightmapprojection(layout, id));
        constexpr int overlap = 1;
        const int limit = min(128, layout.size - 2*layout.padding) - 2*overlap;
        using TileKey = std::tuple<uint, int, int>;
        struct Tile
        {
            std::vector<uint> sampletriangles, drawtriangles;
        };
        std::map<TileKey, Tile> tiles;
        for(uint id = 0; id < layout.triangles.size(); ++id)
        {
            const LightmapPolygon projection = layout.projections[id];
            if(lightmaparea(projection) <= 0)
            {
                ++layout.degenerate;
                continue;
            }
            double ymin = projection.points[0].y, ymax = ymin;
            loopi(3)
            {
                ymin = min(ymin, projection.points[i].y);
                ymax = max(ymax, projection.points[i].y);
            }
            for(int y = int(floor((ymin - overlap)/limit))*limit; y < ymax + overlap; y += limit)
            {
                const LightmapPolygon row = clipedge(clipedge(projection, false, y - overlap, 1), false, y + limit + overlap, -1);
                if(lightmaparea(row) <= 0) continue;
                double xmin = row.points[0].x, xmax = xmin;
                loopi(row.count)
                {
                    xmin = min(xmin, row.points[i].x);
                    xmax = max(xmax, row.points[i].x);
                }
                for(int x = int(floor((xmin - overlap)/limit))*limit; x < xmax + overlap; x += limit)
                {
                    if(lightmaparea(cliplightmap(row, { x - overlap, y - overlap, limit + 2*overlap, limit + 2*overlap })) <= 0) continue;
                    Tile &tile = tiles[{ layout.triangles[id].surface, y, x }];
                    tile.sampletriangles.push_back(id);
                    if(lightmaparea(cliplightmap(projection, { x, y, limit, limit })) > 0) tile.drawtriangles.push_back(id);
                }
            }
        }

        std::vector<std::vector<uint>> references(layout.triangles.size());
        for(const auto &entry : tiles)
        {
            const Tile &tile = entry.second;
            if(tile.drawtriangles.empty()) continue;
            const auto [surface, y, x] = entry.first;
            const uint chart = uint(layout.charts.size()), first = uint(layout.charttriangles.size());
            layout.charttriangles.insert(layout.charttriangles.end(), tile.sampletriangles.begin(), tile.sampletriangles.end());
            // Crop the packed sample rectangle to covered cells, keeping the cross-tile border.
            double xmin = x + limit + overlap, ymin = y + limit + overlap, xmax = x - overlap, ymax = y - overlap;
            for(uint id : tile.sampletriangles)
            {
                const LightmapPolygon polygon = cliplightmap(layout.projections[id],
                                                            { x - overlap, y - overlap, limit + 2*overlap, limit + 2*overlap });
                loopi(polygon.count)
                {
                    xmin = min(xmin, polygon.points[i].x);
                    ymin = min(ymin, polygon.points[i].y);
                    xmax = max(xmax, polygon.points[i].x);
                    ymax = max(ymax, polygon.points[i].y);
                }
            }
            const int left = int(floor(xmin)), bottom = int(floor(ymin));
            const LightmapRect samples = { left, bottom, int(ceil(xmax)) - left, int(ceil(ymax)) - bottom };
            LightmapTriangle &firsttriangle = layout.triangles[surface];
            if(!firsttriangle.surfacecharts) firsttriangle.firstsurfacechart = chart;
            ++firsttriangle.surfacecharts;
            layout.charts.push_back({ surface, 0, first, uint(tile.sampletriangles.size()), { x, y, limit, limit }, samples, {}, 0, 0 });
            for(uint id : tile.drawtriangles) references[id].push_back(chart);
        }
        for(uint id = 0; id < layout.triangles.size(); ++id)
        {
            LightmapTriangle &triangle = layout.triangles[id];
            triangle.firstchart = uint(layout.trianglecharts.size());
            triangle.charts = uint(references[id].size());
            layout.trianglecharts.insert(layout.trianglecharts.end(), references[id].begin(), references[id].end());
        }
    }

    vec2 lightmapatlasuv(const LightmapLayout &layout, const LightmapChart &chart, const vec2 &grid)
    {
        return vec2(grid.x - chart.samples.x + chart.atlas.x + layout.padding, grid.y - chart.samples.y + chart.atlas.y + layout.padding)
            .div(float(layout.size));
    }

    vec2 lightmapbaseweights(const LightmapTriangle &triangle, const vec &basepos)
    {
        const vertex *vertices = triangle.array->vdata;
        const vec &origin = vertices[triangle.index[0]].pos;
        const vec a = vec(vertices[triangle.index[1]].pos).sub(origin), b = vec(vertices[triangle.index[2]].pos).sub(origin),
                  p = vec(basepos).sub(origin);
        // Solve in the dominant 2D projection to avoid the squared condition number of a Gram solve.
        const vec n = vec().cross(a, b);
        const int normalaxis = fabsf(n.x) > fabsf(n.y) ? (fabsf(n.x) > fabsf(n.z) ? 0 : 2) : (fabsf(n.y) > fabsf(n.z) ? 1 : 2);
        const int u = (normalaxis + 1)%3, v = (normalaxis + 2)%3;
        const double det = double(a[u])*b[v] - double(a[v])*b[u];
        return vec2(float((double(p[u])*b[v] - double(p[v])*b[u])/det), float((double(a[u])*p[v] - double(a[v])*p[u])/det));
    }

    LightmapPoint lightmapgridpoint(const LightmapPolygon &projection, const vec2 &weights)
    {
        const LightmapPoint &o = projection.points[0];
        const LightmapPoint s = subtract(projection.points[1], o), t = subtract(projection.points[2], o);
        const double w1 = weights.x, w2 = weights.y;
        return { o.x + s.x*w1 + t.x*w2, o.y + s.y*w1 + t.y*w2 };
    }

    int lightmapchartat(const LightmapLayout &layout, uint triangle, const vec &basepos, vec2 &uv)
    {
        if(triangle >= layout.triangles.size()) return -1;
        const LightmapTriangle &source = layout.triangles[triangle];
        if(!source.charts) return -1;
        const LightmapPoint point = lightmapgridpoint(layout.projections[triangle], lightmapbaseweights(source, basepos));
        for(uint ref = source.firstchart; ref < source.firstchart + source.charts; ++ref)
        {
            const uint id = layout.trianglecharts[ref];
            const LightmapChart &chart = layout.charts[id];
            const LightmapRect &rect = chart.tile;
            if(point.x < rect.x - 1e-7 || point.x > rect.x + rect.w + 1e-7 ||
               point.y < rect.y - 1e-7 || point.y > rect.y + rect.h + 1e-7) continue;
            uv = lightmapatlasuv(layout, chart, vec2(float(point.x), float(point.y)));
            return int(id);
        }
        return -1;
    }
}
