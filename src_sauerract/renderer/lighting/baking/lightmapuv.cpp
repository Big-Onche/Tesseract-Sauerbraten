// Altered from Sauerbraten src/engine/lightmap.cpp (setupsurface).
// The original source license is reproduced in sauerbraten-license.txt.
#include "lightmapinternal.h"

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
    }

    LightmapPolygon lightmapprojection(const LightmapTriangle &triangle, float density)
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

    vec2 lightmapweights(const LightmapPolygon &triangle, const LightmapPoint &point)
    {
        const LightmapPoint a = subtract(triangle.points[1], triangle.points[0]), b = subtract(triangle.points[2], triangle.points[0]),
                            p = subtract(point, triangle.points[0]);
        const double area = cross(a, b);
        const float u = float(clamp(cross(p, b)/area, 0.0, 1.0));
        return vec2(u, clamp(float(cross(a, p)/area), 0.0f, 1.0f - u));
    }

    void projectlightmaps(LightmapLayout &layout)
    {
        LightmapProfile timer(profiling::LIGHTMAP_UV);
        // Keep Sauerbraten's 128-lumel chart limit without clamping the world-space density.
        const int limit = min(128, layout.size - 2*layout.padding);
        for(uint i = 0; i < layout.triangles.size(); ++i)
        {
            LightmapTriangle &triangle = layout.triangles[i];
            triangle.firstchart = uint(layout.charts.size());
            const LightmapPolygon projection = lightmapprojection(triangle, layout.density);
            if(!projection.count)
            {
                ++layout.degenerate;
                continue;
            }
            double xmax = 0, ymax = 0;
            loopj(3)
            {
                xmax = max(xmax, projection.points[j].x);
                ymax = max(ymax, projection.points[j].y);
            }
            const int width = max(1, int(ceil(xmax))), height = max(1, int(ceil(ymax)));
            for(int y = 0; y < height; y += limit)
            {
                const int rows = min(limit, height - y);
                const LightmapPolygon strip = cliplightmap(projection, { 0, y, width, rows });
                if(lightmaparea(strip) <= 0) continue;
                double lo = xmax, hi = 0;
                loopj(strip.count)
                {
                    lo = min(lo, strip.points[j].x);
                    hi = max(hi, strip.points[j].x);
                }
                for(int x = int(lo)/limit*limit; x < hi; x += limit)
                {
                    const LightmapRect tile = { x, y, min(limit, width - x), rows };
                    if(lightmaparea(cliplightmap(projection, tile)) > 0) layout.charts.push_back({ i, 0, tile, {}, 0, 0 });
                }
            }
            triangle.charts = uint(layout.charts.size()) - triangle.firstchart;
        }
    }

    vec2 lightmapatlasuv(const LightmapLayout &layout, const LightmapChart &chart, const vec2 &grid)
    {
        return vec2(grid.x - chart.tile.x + chart.atlas.x + layout.padding, grid.y - chart.tile.y + chart.atlas.y + layout.padding)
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
        const double w1 = clamp(double(weights.x), 0.0, 1.0), w2 = clamp(double(weights.y), 0.0, 1.0 - w1);
        return { o.x + s.x*w1 + t.x*w2, o.y + s.y*w1 + t.y*w2 };
    }

    int lightmapchartat(const LightmapLayout &layout, uint triangle, const vec &basepos, vec2 &uv)
    {
        if(triangle >= layout.triangles.size()) return -1;
        const LightmapTriangle &source = layout.triangles[triangle];
        if(!source.charts) return -1;
        const LightmapPoint point = lightmapgridpoint(lightmapprojection(source, layout.density), lightmapbaseweights(source, basepos));
        for(uint id = source.firstchart; id < source.firstchart + source.charts; ++id)
        {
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
