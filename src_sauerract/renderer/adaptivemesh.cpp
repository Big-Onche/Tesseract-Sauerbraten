/*
 * Adaptive triangulation is derived from hmm by Michael Fogleman:
 * https://github.com/fogleman/hmm
 *
 * Copyright (C) 2019 Michael Fogleman
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "adaptivemesh.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>

VARFP(adaptivemesh, 0, 0, 1, { renderer::adaptivemesh::invalidate(); allchanged(); });
FVARFP(adaptivemesherror, 0.0f, 0.002f, 1.0f, { renderer::adaptivemesh::invalidate(); allchanged(); });
VARFP(adaptivemeshmaxtris, 2, 8192, 1<<20, { renderer::adaptivemesh::invalidate(); allchanged(); });
FVARFP(adaptivemeshfilter, 0.0f, 0.0f, 8.0f, { renderer::adaptivemesh::invalidate(); allchanged(); });
FVARP(adaptivemeshdistance, 0.0f, 256.0f, 1.0e6f);
FVARP(adaptivemeshfadedistance, 0.0f, 192.0f, 1.0e6f);
FVARP(adaptivemeshhysteresis, 0.0f, 0.0f, 1.0e6f);
FVARP(adaptivemeshprefetchdistance, 0.0f, 0.0f, 1.0e6f);
// 0 off, 1 adaptive triangle outlines, 2 displacement height maps.
VARP(adaptivemeshdebug, 0, 0, 2);
VARP(adaptivemeshthreads, 0, 0, 64);
extern bvec outlinecolour;
extern int dtoutline;

namespace renderer
{
    namespace adaptivemesh
    {
        namespace
        {
            struct point
            {
                int x, y;

                point() : x(0), y(0) {}
                point(int x, int y) : x(x), y(y) {}

                bool operator==(const point &other) const { return x == other.x && y == other.y; }
            };

            struct heightfield
            {
                int width, height;
                std::vector<float> values;

                float at(const point &p) const { return values[p.y*width + p.x]; }
                float at(int x, int y) const { return values[y*width + x]; }
            };

            struct candidate
            {
                point location;
                float error;

                candidate() : error(0) {}
                candidate(const point &location, float error) : location(location), error(error) {}
            };

            static mesh inspectedmesh;
            static statistics inspectedstats;

            struct worldstatistics
            {
                enum { REASON_NONE = 0, REASON_DISABLED, REASON_NO_SLOT, REASON_NO_SHADER, REASON_SCROLLING, REASON_NO_HEIGHTMAP,
                       REASON_NO_DIFFUSE, REASON_NO_DISPLACEMENT, REASON_HEIGHTMAP_LOAD, REASON_INVALID_UV, REASON_DEGENERATE_NORMAL,
                       REASON_VERTEX_LIMIT, REASON_INDEX_LIMIT, REASON_EMPTY_PROJECTION, REASON_COUNT };

                int surfaces, adaptedsurfaces, partialbatches, failedsurfaces, ineligiblesurfaces, heightmappedsurfaces, sourcebatches,
                    originaltriangles, adaptivetriangles, fallbacktriangles, generationmillis, sharededges, constrainededges, constrainedvertices,
                    materialboundaries, uvboundaries, transitiontriangles, reasons[REASON_COUNT];
                size_t memorybytes;
                float mindisplacement, maxdisplacement;

                worldstatistics() { reset(); }

                void reset()
                {
                    surfaces = adaptedsurfaces = partialbatches = failedsurfaces = ineligiblesurfaces = heightmappedsurfaces = sourcebatches = 0;
                    originaltriangles = adaptivetriangles = fallbacktriangles = generationmillis = 0;
                    sharededges = constrainededges = constrainedvertices = materialboundaries = uvboundaries = transitiontriangles = 0;
                    memset(reasons, 0, sizeof(reasons));
                    memorybytes = 0;
                    mindisplacement = maxdisplacement = 0;
                }
            };

            struct boundarypoint
            {
                int64_t coordinate[3];

                boundarypoint() { coordinate[0] = coordinate[1] = coordinate[2] = 0; }
                boundarypoint(const vec &position)
                {
                    loopk(3) coordinate[k] = int64_t(floor(position[k]*4096.0f + 0.5f));
                }

                bool operator<(const boundarypoint &other) const
                {
                    loopk(3) if(coordinate[k] != other.coordinate[k]) return coordinate[k] < other.coordinate[k];
                    return false;
                }

                bool operator==(const boundarypoint &other) const
                {
                    loopk(3) if(coordinate[k] != other.coordinate[k]) return false;
                    return true;
                }
            };

            struct boundarykey
            {
                boundarypoint endpoints[2];

                boundarykey() {}
                boundarykey(const vec &a, const vec &b)
                {
                    endpoints[0] = boundarypoint(a);
                    endpoints[1] = boundarypoint(b);
                    if(endpoints[1] < endpoints[0]) swap(endpoints[0], endpoints[1]);
                }

                bool operator<(const boundarykey &other) const
                {
                    if(endpoints[0] < other.endpoints[0]) return true;
                    if(other.endpoints[0] < endpoints[0]) return false;
                    return endpoints[1] < other.endpoints[1];
                }
            };

            struct sourcemesh
            {
                struct vertex
                {
                    vec2 uv;
                    float height;
                };

                std::vector<vertex> vertices;
                std::vector<uint> indices;
                float minheight = 0, maxheight = 0;

                size_t memoryusage() const
                {
                    return sizeof(*this) + vertices.capacity()*sizeof(vertex) + indices.capacity()*sizeof(uint);
                }
            };

            struct boundaryincident
            {
                const sourcemesh *source;
                vec2 uv[2];
                vec normal;
                float scale, bias;
                bool adaptive;

                boundaryincident() : source(NULL), scale(0), bias(0), adaptive(false) {}
            };

            enum boundarypolicy
            {
                BOUNDARY_CONTINUOUS,
                BOUNDARY_ATTENUATE
            };

            struct boundaryinfo
            {
                std::vector<boundaryincident> incidents;
                boundarypolicy policy;

                boundaryinfo() : policy(BOUNDARY_ATTENUATE) {}
            };

            struct surfaceregistration
            {
                const VSlot *vslot, *layer;
                int layermask;
                const vector<::vertex> *vertices;
                const vector<uint> *indices;
            };

            struct cachedelement
            {
                std::vector<uint> adaptiveindices, originalindices;
            };

            struct regioncache
            {
                std::vector<cachedelement> elements;
                int indexcapacity, adaptivevertices;
                int positionserial;
                bool active;

                regioncache() : indexcapacity(0), adaptivevertices(0), positionserial(-1), active(true) {}
            };

            static std::unordered_map<vtxarray *, regioncache> regioncaches;
            static std::map<boundarykey, boundaryinfo> worldboundaries;
            static std::vector<surfaceregistration> surfaces;
            static size_t regionindices = 0;
            static int regionbasevertices = 0;
            static float builddisplacementmargin = 0;
            static worldstatistics worldstats;
            static int dynamicreportmillis = 0, dynamicreporthash = -1;
            static int positionmillis = -1, positionserial = 0;
            static vec lastposition;
            static float lastactivationdistance = -1.0f, lastactivationhysteresis = -1.0f, lastprefetchdistance = -1.0f;
            static bool deferred = false, bakecanceled = false;
            // These limits bound expansion work and keep indices well within the signed engine vector limits.
            static constexpr size_t regionvertexlimit = 1 << 20, regionindexlimit = 3 << 20;
            static constexpr uint64_t trianglevisitlimit = 1 << 23;

            static int edge(const point &a, const point &b, const point &c)
            {
                return (b.x - c.x)*(a.y - c.y) - (b.y - c.y)*(a.x - c.x);
            }

            static candidate findcandidate(const heightfield &field, const point &p0, const point &p1, const point &p2)
            {
                point lo(min(p0.x, min(p1.x, p2.x)), min(p0.y, min(p1.y, p2.y)));
                point hi(max(p0.x, max(p1.x, p2.x)), max(p0.y, max(p1.y, p2.y)));
                int w00 = edge(p1, p2, lo), w01 = edge(p2, p0, lo), w02 = edge(p0, p1, lo);
                const int a01 = p1.y - p0.y, b01 = p0.x - p1.x;
                const int a12 = p2.y - p1.y, b12 = p1.x - p2.x;
                const int a20 = p0.y - p2.y, b20 = p2.x - p0.x;
                const float area = float(edge(p0, p1, p2));
                if(area == 0) return candidate();
                const float z0 = field.at(p0), z1 = (field.at(p1) - z0)/area, z2 = (field.at(p2) - z0)/area;
                float maxerror = 0;
                point best;

                for(int y = lo.y; y <= hi.y; ++y)
                {
                    int dx = 0;
                    if(w00 < 0 && a12) dx = max(dx, -w00/a12);
                    if(w01 < 0 && a20) dx = max(dx, -w01/a20);
                    if(w02 < 0 && a01) dx = max(dx, -w02/a01);
                    int w0 = w00 + a12*dx, w1 = w01 + a20*dx, w2 = w02 + a01*dx;
                    bool inside = false;
                    for(int x = lo.x + dx; x <= hi.x; ++x)
                    {
                        if(w0 >= 0 && w1 >= 0 && w2 >= 0)
                        {
                            inside = true;
                            float error = fabsf(z0 + z1*w1 + z2*w2 - field.at(x, y));
                            if(error > maxerror && w0 != area && w1 != area && w2 != area)
                            {
                                maxerror = error;
                                best = point(x, y);
                            }
                        }
                        else if(inside) break;
                        w0 += a12;
                        w1 += a20;
                        w2 += a01;
                    }
                    w00 += b12;
                    w01 += b20;
                    w02 += b01;
                }

                if(best == p0 || best == p1 || best == p2) maxerror = 0;
                return candidate(best, maxerror);
            }

            static int filtercoordinate(int value, int period)
            {
                value %= period;
                return value < 0 ? value + period : value;
            }

            static void filterheightfield(heightfield &field, float strength)
            {
                if(strength <= 0) return;
                int radius = clamp(int(ceilf(strength*2.0f)), 1, 16);
                float sigma = max(strength, 0.5f), weights[33], sum = 0;
                for(int i = -radius; i <= radius; ++i)
                {
                    float weight = expf(-float(i*i)/(2.0f*sigma*sigma));
                    weights[i + radius] = weight;
                    sum += weight;
                }
                for(int i = 0; i <= 2*radius; ++i) weights[i] /= sum;

                std::vector<float> temporary(field.values.size());
                loop(y, field.height) loop(x, field.width)
                {
                    float value = 0;
                    for(int i = -radius; i <= radius; ++i)
                        value += field.at(filtercoordinate(x + i, field.width - 1), y)*weights[i + radius];
                    temporary[y*field.width + x] = value;
                }
                loop(y, field.height) temporary[y*field.width + field.width - 1] = temporary[y*field.width];

                loop(y, field.height) loop(x, field.width)
                {
                    float value = 0;
                    for(int i = -radius; i <= radius; ++i)
                    {
                        int sourcey = filtercoordinate(y + i, field.height - 1);
                        value += temporary[sourcey*field.width + x]*weights[i + radius];
                    }
                    field.values[y*field.width + x] = clamp(value, 0.0f, 1.0f);
                }
                loop(x, field.width) field.values[(field.height - 1)*field.width + x] = field.values[x];
            }

            class triangulator
            {
                const heightfield &field;
                std::vector<point> points, candidates;
                std::vector<int> triangles, halfedges, queueindexes, queue, pending;
                std::vector<float> errors;
                std::vector<bool> occupied;

                bool queueless(int i, int j) const { return -errors[queue[i]] < -errors[queue[j]]; }

                void queueswap(int i, int j)
                {
                    int a = queue[i], b = queue[j];
                    queue[i] = b;
                    queue[j] = a;
                    queueindexes[a] = j;
                    queueindexes[b] = i;
                }

                void queueup(int j)
                {
                    for(;;)
                    {
                        int i = (j - 1)/2;
                        if(i == j || !queueless(j, i)) break;
                        queueswap(i, j);
                        j = i;
                    }
                }

                bool queuedown(int i, int count)
                {
                    int start = i;
                    for(;;)
                    {
                        int left = 2*i + 1;
                        if(left >= count || left < 0) break;
                        int right = left + 1, child = right < count && queueless(right, left) ? right : left;
                        if(!queueless(child, i)) break;
                        queueswap(i, child);
                        i = child;
                    }
                    return i > start;
                }

                void queuepush(int triangle)
                {
                    queueindexes[triangle] = int(queue.size());
                    queue.push_back(triangle);
                    queueup(int(queue.size()) - 1);
                }

                int queuepopback()
                {
                    int triangle = queue.back();
                    queue.pop_back();
                    queueindexes[triangle] = -1;
                    return triangle;
                }

                void queueremove(int triangle)
                {
                    int index = queueindexes[triangle];
                    if(index < 0)
                    {
                        std::vector<int>::iterator found = std::find(pending.begin(), pending.end(), triangle);
                        if(found != pending.end())
                        {
                            *found = pending.back();
                            pending.pop_back();
                        }
                        return;
                    }
                    int last = int(queue.size()) - 1;
                    if(index != last)
                    {
                        queueswap(index, last);
                        if(!queuedown(index, last)) queueup(index);
                    }
                    queuepopback();
                }

                int addpoint(const point &p)
                {
                    occupied[size_t(p.y)*field.width + p.x] = true;
                    points.push_back(p);
                    return int(points.size()) - 1;
                }

                int addtriangle(int a, int b, int c, int ab, int bc, int ca, int target = -1)
                {
                    if(target < 0)
                    {
                        target = int(triangles.size());
                        triangles.push_back(a);
                        triangles.push_back(b);
                        triangles.push_back(c);
                        halfedges.push_back(ab);
                        halfedges.push_back(bc);
                        halfedges.push_back(ca);
                        candidates.push_back(point());
                        errors.push_back(0);
                        queueindexes.push_back(-1);
                    }
                    else
                    {
                        triangles[target] = a;
                        triangles[target + 1] = b;
                        triangles[target + 2] = c;
                        halfedges[target] = ab;
                        halfedges[target + 1] = bc;
                        halfedges[target + 2] = ca;
                    }
                    if(ab >= 0) halfedges[ab] = target;
                    if(bc >= 0) halfedges[bc] = target + 1;
                    if(ca >= 0) halfedges[ca] = target + 2;
                    pending.push_back(target/3);
                    return target;
                }

                void legalize(int a)
                {
                    int b = halfedges[a];
                    if(b < 0) return;
                    int a0 = a - a%3, b0 = b - b%3;
                    int al = a0 + (a + 1)%3, ar = a0 + (a + 2)%3;
                    int bl = b0 + (b + 2)%3, br = b0 + (b + 1)%3;
                    int p0 = triangles[ar], pr = triangles[a], pl = triangles[al], p1 = triangles[bl];
                    const point &pa = points[p0], &pb = points[pr], &pc = points[pl], &pp = points[p1];
                    int64_t dx = pa.x - pp.x, dy = pa.y - pp.y;
                    int64_t ex = pb.x - pp.x, ey = pb.y - pp.y;
                    int64_t fx = pc.x - pp.x, fy = pc.y - pp.y;
                    int64_t ap = dx*dx + dy*dy, bp = ex*ex + ey*ey, cp = fx*fx + fy*fy;
                    if(dx*(ey*cp - bp*fy) - dy*(ex*cp - bp*fx) + ap*(ex*fy - ey*fx) >= 0) return;
                    int hal = halfedges[al], har = halfedges[ar], hbl = halfedges[bl], hbr = halfedges[br];
                    queueremove(a/3);
                    queueremove(b/3);
                    int t0 = addtriangle(p0, p1, pl, -1, hbl, hal, a0);
                    int t1 = addtriangle(p1, p0, pr, t0, har, hbr, b0);
                    legalize(t0 + 1);
                    legalize(t1 + 2);
                }

                void flush()
                {
                    for(size_t i = 0; i < pending.size(); ++i)
                    {
                        int triangle = pending[i], base = triangle*3;
                        candidate found = findcandidate(field, points[triangles[base]], points[triangles[base + 1]], points[triangles[base + 2]]);
                        candidates[triangle] = found.location;
                        errors[triangle] = found.error;
                        queuepush(triangle);
                    }
                    pending.clear();
                }

                static bool collinear(const point &a, const point &b, const point &c)
                {
                    return (b.y - a.y)*(c.x - b.x) == (c.y - b.y)*(b.x - a.x);
                }

                bool containspoint(int triangle, const point &p) const
                {
                    int base = triangle*3;
                    return edge(points[triangles[base + 1]], points[triangles[base + 2]], p) >= 0 &&
                           edge(points[triangles[base + 2]], points[triangles[base]], p) >= 0 &&
                           edge(points[triangles[base]], points[triangles[base + 1]], p) >= 0;
                }

                int findtriangle(const point &p) const
                {
                    for(size_t i = 0; i < queue.size(); ++i) if(containspoint(queue[i], p)) return queue[i];
                    return -1;
                }

                void split(int triangle, const point &p)
                {
                    queueremove(triangle);
                    int e0 = triangle*3, e1 = e0 + 1, e2 = e0 + 2;
                    int p0 = triangles[e0], p1 = triangles[e1], p2 = triangles[e2], pn = addpoint(p);

                    int edgeindex = collinear(points[p0], points[p1], p) ? e0 :
                                    (collinear(points[p1], points[p2], p) ? e1 :
                                    (collinear(points[p2], points[p0], p) ? e2 : -1));
                    if(edgeindex >= 0)
                    {
                        int a0 = edgeindex - edgeindex%3, al = a0 + (edgeindex + 1)%3, ar = a0 + (edgeindex + 2)%3;
                        int opposite = triangles[ar], right = triangles[edgeindex], left = triangles[al];
                        int hal = halfedges[al], har = halfedges[ar], adjacent = halfedges[edgeindex];
                        if(adjacent < 0)
                        {
                            int t0 = addtriangle(pn, opposite, right, -1, har, -1, a0);
                            int t1 = addtriangle(opposite, pn, left, t0, -1, hal);
                            legalize(t0 + 1);
                            legalize(t1 + 2);
                        }
                        else
                        {
                            int b0 = adjacent - adjacent%3, bl = b0 + (adjacent + 2)%3, br = b0 + (adjacent + 1)%3;
                            int other = triangles[bl], hbl = halfedges[bl], hbr = halfedges[br];
                            queueremove(adjacent/3);
                            int t0 = addtriangle(opposite, right, pn, har, -1, -1, a0);
                            int t1 = addtriangle(right, other, pn, hbr, -1, t0 + 1, b0);
                            int t2 = addtriangle(other, left, pn, hbl, -1, t1 + 1);
                            int t3 = addtriangle(left, opposite, pn, hal, t0 + 2, t2 + 1);
                            legalize(t0);
                            legalize(t1);
                            legalize(t2);
                            legalize(t3);
                        }
                    }
                    else
                    {
                        int h0 = halfedges[e0], h1 = halfedges[e1], h2 = halfedges[e2];
                        int t0 = addtriangle(p0, p1, pn, h0, -1, -1, e0);
                        int t1 = addtriangle(p1, p2, pn, h1, -1, t0 + 1);
                        int t2 = addtriangle(p2, p0, pn, h2, t0 + 2, t1 + 1);
                        legalize(t0);
                        legalize(t1);
                        legalize(t2);
                    }
                    flush();
                }

                bool haspoint(const point &p) const
                {
                    return occupied[size_t(p.y)*field.width + p.x];
                }

            public:
                triangulator(const heightfield &field) : field(field), occupied(field.values.size()) {}

                stopreason run(float maxerror, int maxtriangles, const std::atomic<bool> *canceled)
                {
                    int p0 = addpoint(point(0, 0)), p1 = addpoint(point(field.width - 1, 0));
                    int p2 = addpoint(point(0, field.height - 1)), p3 = addpoint(point(field.width - 1, field.height - 1));
                    int t0 = addtriangle(p3, p0, p2, -1, -1, -1);
                    addtriangle(p0, p3, p1, t0, -1, -1);
                    flush();

                    for(;;)
                    {
                        if(canceled && *canceled) return STOP_INVALID_INPUT;
                        float error = errors[queue[0]];
                        if(error <= maxerror) return error == 0 ? STOP_EXACT : STOP_ERROR;
                        int triangle = queue[0];
                        point p = candidates[triangle], opposite = p;
                        if(p.x == 0 || p.x == field.width - 1) opposite.x = field.width - 1 - p.x;
                        else if(p.y == 0 || p.y == field.height - 1) opposite.y = field.height - 1 - p.y;
                        // An interior split adds two triangles. A boundary split adds one on each side.
                        if(int(queue.size()) + 2 > maxtriangles) return STOP_TRIANGLE_BUDGET;
                        if(haspoint(p)) return STOP_INVALID_INPUT;
                        split(triangle, p);
                        if(!(opposite == p))
                        {
                            int paired = findtriangle(opposite);
                            if(paired < 0 || haspoint(opposite)) return STOP_INVALID_INPUT;
                            split(paired, opposite);
                        }
                    }
                }

                const std::vector<point> &getpoints() const { return points; }

                void gettriangles(std::vector<uint> &output) const
                {
                    output.reserve(queue.size()*3);
                    for(size_t i = 0; i < queue.size(); ++i)
                    {
                        int base = queue[i]*3;
                        output.push_back(uint(triangles[base]));
                        output.push_back(uint(triangles[base + 1]));
                        output.push_back(uint(triangles[base + 2]));
                    }
                }
            };

            static void evaluatemesh(const heightfield &field, mesh &output)
            {
                output.triangleerrors.assign(output.indices.size()/3, 0);
                std::vector<float> sampleerrors(field.values.size(), -1.0f);
                loopi(int(output.indices.size()/3))
                {
                    const vertex &v0 = output.vertices[output.indices[i*3]], &v1 = output.vertices[output.indices[i*3 + 1]],
                                 &v2 = output.vertices[output.indices[i*3 + 2]];
                    point p0(int(v0.texcoord.x*(field.width - 1) + 0.5f), int(v0.texcoord.y*(field.height - 1) + 0.5f));
                    point p1(int(v1.texcoord.x*(field.width - 1) + 0.5f), int(v1.texcoord.y*(field.height - 1) + 0.5f));
                    point p2(int(v2.texcoord.x*(field.width - 1) + 0.5f), int(v2.texcoord.y*(field.height - 1) + 0.5f));
                    int area = edge(p0, p1, p2);
                    point lo(min(p0.x, min(p1.x, p2.x)), min(p0.y, min(p1.y, p2.y)));
                    point hi(max(p0.x, max(p1.x, p2.x)), max(p0.y, max(p1.y, p2.y)));
                    for(int y = lo.y; y <= hi.y; ++y) for(int x = lo.x; x <= hi.x; ++x)
                    {
                        point p(x, y);
                        int w0 = edge(p1, p2, p), w1 = edge(p2, p0, p), w2 = edge(p0, p1, p);
                        if(w0 < 0 || w1 < 0 || w2 < 0) continue;
                        float interpolated = (field.at(p0)*w0 + field.at(p1)*w1 + field.at(p2)*w2)/float(area);
                        float error = fabsf(interpolated - field.at(p));
                        output.triangleerrors[i] = max(output.triangleerrors[i], error);
                        sampleerrors[y*field.width + x] = error;
                    }
                }

                double total = 0;
                output.maxerror = 0;
                for(size_t i = 0; i < sampleerrors.size(); ++i)
                {
                    float error = max(sampleerrors[i], 0.0f);
                    total += error;
                    output.maxerror = max(output.maxerror, error);
                }
                output.averageerror = float(total/sampleerrors.size());
                for(size_t i = 0; i < output.indices.size(); ++i)
                {
                    vertex &v = output.vertices[output.indices[i]];
                    v.error = max(v.error, output.triangleerrors[i/3]);
                }
            }

            static void generatenormals(mesh &output)
            {
                for(size_t i = 0; i < output.vertices.size(); ++i) output.vertices[i].normal = vec(0, 0, 0);
                loopi(int(output.indices.size()/3))
                {
                    vertex &a = output.vertices[output.indices[i*3]], &b = output.vertices[output.indices[i*3 + 1]],
                           &c = output.vertices[output.indices[i*3 + 2]];
                    vec ab = vec(b.position).sub(a.position), ac = vec(c.position).sub(a.position), normal;
                    normal.cross(ab, ac);
                    a.normal.add(normal);
                    b.normal.add(normal);
                    c.normal.add(normal);
                }
                for(size_t i = 0; i < output.vertices.size(); ++i)
                {
                    if(output.vertices[i].normal.squaredlen() > 1e-20f) output.vertices[i].normal.normalize();
                    else output.vertices[i].normal = vec(0, 0, 1);
                }
            }

            static const char *stopname(stopreason reason)
            {
                switch(reason)
                {
                    case STOP_ERROR: return "error threshold";
                    case STOP_TRIANGLE_BUDGET: return "triangle budget";
                    case STOP_EXACT: return "exact representation";
                    default: return "invalid input";
                }
            }

            static options currentoptions()
            {
                options result;
                result.maxerror = adaptivemesherror;
                result.maxtriangles = adaptivemeshmaxtris;
                result.filter = adaptivemeshfilter;
                return result;
            }

            static std::string materialfilename(const Slot &slot, const Slot::Tex &texture)
            {
                const char *separator = strrchr(texture.name, '>');
                if(!separator) return std::string(slot.texturedir()) + "/" + texture.name;
                return std::string(texture.name, separator + 1) + slot.texturedir() + "/" + (separator + 1);
            }

            static const float *findmaterialparam(const Slot &slot, const VSlot &vslot, const char *name)
            {
                loopv(vslot.params) if(vslot.params[i].name && !strcmp(vslot.params[i].name, name)) return vslot.params[i].val;
                loopv(slot.params) if(slot.params[i].name && !strcmp(slot.params[i].name, name)) return slot.params[i].val;
                if(slot.shader) loopv(slot.shader->defaultparams)
                    if(slot.shader->defaultparams[i].name && !strcmp(slot.shader->defaultparams[i].name, name))
                        return slot.shader->defaultparams[i].val;
                return NULL;
            }

            static int depthtexture(const Slot &slot)
            {
                loopv(slot.sts) if(slot.sts[i].type == TEX_DEPTH) return i;
                return -1;
            }

            static Texture *debugheighttexture(const elementset &element, bool &alphachannel)
            {
                VSlot &vslot = lookupvslot(element.texture);
                int heightindex = vslot.slot ? depthtexture(*vslot.slot) : -1;
                if(heightindex < 0) return NULL;
                Slot::Tex &height = vslot.slot->sts[heightindex];
                alphachannel = height.combined >= 0;
                int textureindex = alphachannel ? height.combined : heightindex;
                Texture *texture = vslot.slot->sts[textureindex].t;
                return texture != notexture ? texture : NULL;
            }

            static Texture *diffusetexture(const Slot &slot)
            {
                loopv(slot.sts) if(slot.sts[i].type == TEX_DIFFUSE) return slot.sts[i].t;
                return NULL;
            }

            static void materiallayers(const VSlot &vslot, const VSlot *other, int layermask, const VSlot *&base, const VSlot *&layer)
            {
                base = !other || layermask&LAYER_TOP ? &vslot : other;
                layer = !other ? NULL : (layermask&LAYER_TOP ? other : &vslot);
            }

            static const char *reasonname(int reason)
            {
                static const char *const names[worldstatistics::REASON_COUNT] =
                {
                    "none", "adaptive meshing disabled", "missing slot", "missing shader", "animated texture scroll", "no heightmap",
                    "no diffuse texture", "no displacement parameters", "heightmap load/generation failed",
                    "invalid or degenerate UV domain", "degenerate displacement normal", "vertex capacity exhausted",
                    "index capacity exhausted", "empty clipped projection"
                };
                return reason >= 0 && reason < worldstatistics::REASON_COUNT ? names[reason] : "unknown";
            }

            static void reportbatchfailure(const VSlot &vslot, int surfaces, int reason, bool attempted)
            {
                if(adaptivemeshdebug < 1) return;
                loopi(surfaces)
                    conoutf(attempted ? CON_WARN : CON_INFO, "adaptive surface: vslot %d slot %d triangle %d %s: %s",
                            vslot.index, vslot.slot ? vslot.slot->index : -1, i, attempted ? "failed" : "skipped", reasonname(reason));
            }

            static bool supportedmaterial(const VSlot &vslot, int *reason = NULL)
            {
                int result = worldstatistics::REASON_NONE;
                if(!::adaptivemesh || deferred) result = worldstatistics::REASON_DISABLED;
                else if(!vslot.slot) result = worldstatistics::REASON_NO_SLOT;
                else if(!vslot.slot->shader) result = worldstatistics::REASON_NO_SHADER;
                else if(!vslot.scroll.iszero()) result = worldstatistics::REASON_SCROLLING;
                else if(depthtexture(*vslot.slot) < 0) result = worldstatistics::REASON_NO_HEIGHTMAP;
                else if(!diffusetexture(*vslot.slot) || diffusetexture(*vslot.slot) == notexture) result = worldstatistics::REASON_NO_DIFFUSE;
                else if(!findmaterialparam(*vslot.slot, vslot, "parallaxscale")) result = worldstatistics::REASON_NO_DISPLACEMENT;
                if(reason) *reason = result;
                if(result != worldstatistics::REASON_NONE) return false;
                const Slot &slot = *vslot.slot;
                Texture *diffuse = diffusetexture(slot);
                return diffuse && diffuse != notexture;
            }

            static constexpr uint acmversion = 1, samplingversion = 1;
            static constexpr size_t sourcecachelimit = 64 << 20, inputqueuelimit = 64 << 20;
            static constexpr uint maxheightmapdimension = 1 << 13, maxsourcetriangles = 1 << 20;
            static constexpr uint64_t fnvoffset = 14695981039346656037ULL;

            struct sourceentry
            {
                explicit sourceentry(uint64_t content) : content(content) {}

                sourcemesh geometry;
                uint64_t content;
                uint lastuse = 0;
                size_t diskbytes = 0;
                stopreason stoppedby = STOP_INVALID_INPUT;
            };

            struct sourceinput
            {
                std::shared_ptr<sourceentry> entry;
                std::string keyname, filename;
                uint64_t content, settingshash;
                int width, height;
                options settings;
                std::vector<uchar> samples;
            };

            struct cachestatistics
            {
                std::set<std::string> heightmaps;
                std::map<std::string, size_t> files;
                size_t hits = 0, misses = 0, jobs = 0, peakprojection = 0;
                uint start = 0, loading = 0, generating = 0, elapsed = 0;
            };

            // The render thread owns resource lookup, cache indexing and file I/O.
            // Workers only fill their assigned source meshes while the queue is frozen.
            static std::map<std::string, std::shared_ptr<sourceentry>> sourcecache;
            static std::unordered_map<std::string, std::weak_ptr<sourceentry>> sourcesbyname;
            static std::set<std::string> failedsources;
            static std::unordered_map<const VSlot *, std::shared_ptr<const sourcemesh>> regionsources;
            static std::vector<sourceinput> sourceinputs;
            static size_t queuedbytes = 0;
            static uint sourceclock = 0;
            static cachestatistics buildstats;

            static uint64_t hashbytes(uint64_t hash, const void *buffer, size_t count)
            {
                const uchar *bytes = static_cast<const uchar *>(buffer);
                for(size_t i = 0; i < count; ++i) hash = (hash ^ bytes[i])*1099511628211ULL;
                return hash;
            }

            static uint64_t hashword(uint64_t hash, uint word)
            {
                word = lilswap(word);
                return hashbytes(hash, &word, sizeof(word));
            }

            static uint floatbits(float value)
            {
                uint bits;
                memcpy(&bits, &value, sizeof(bits));
                return bits;
            }

            static bool finitefloat(float value)
            {
                // Finite-math optimizations can remove std::isfinite.
                return (floatbits(value)&0x7F800000U) != 0x7F800000U;
            }

            static bool validheightmap(int width, int height)
            {
                return width > 0 && height > 0 && uint(width) <= maxheightmapdimension && uint(height) <= maxheightmapdimension;
            }

            static heightfield periodicfield(int width, int height)
            {
                return { width + 1, height + 1, std::vector<float>(size_t(width + 1)*(height + 1)) };
            }

            static void prepareperiodicfield(heightfield &field, float filter)
            {
                // The texel lattice spans [0, 1) on each axis. The final row and column close the tile at 1.
                loop(y, field.height - 1) field.values[size_t(y)*field.width + field.width - 1] = field.at(0, y);
                std::copy_n(field.values.begin(), field.width, field.values.begin() + size_t(field.height - 1)*field.width);
                filterheightfield(field, filter);
            }

            static heightfield imagefield(const uchar *pixels, int width, int height, int pitch, int bpp)
            {
                heightfield field = periodicfield(width, height);
                loop(y, height) loop(x, width) field.values[size_t(y)*field.width + x] = pixels[size_t(y)*pitch + x*bpp]/255.0f;
                return field;
            }

            static stopreason generatesource(heightfield &field, const options &settings, sourcemesh &output,
                                             const std::atomic<bool> *canceled = NULL)
            {
                prepareperiodicfield(field, settings.filter);
                triangulator builder(field);
                stopreason result = builder.run(settings.maxerror, settings.maxtriangles, canceled);
                if(result == STOP_INVALID_INPUT) return result;
                const std::vector<point> &points = builder.getpoints();
                output.vertices.reserve(points.size());
                output.minheight = output.maxheight = field.values[0];
                for(const point &p : points)
                {
                    float height = field.at(p);
                    output.vertices.push_back({ vec2(float(p.x)/(field.width - 1), float(p.y)/(field.height - 1)), height });
                    output.minheight = min(output.minheight, height);
                    output.maxheight = max(output.maxheight, height);
                }
                builder.gettriangles(output.indices);
                return result;
            }

            static std::string acmfilename(std::string &resource, uint64_t settingshash)
            {
                std::replace(resource.begin(), resource.end(), '\\', '/');
                if(resource.compare(0, 17, "packages/texture/") == 0) resource.erase(9, 8);
                else if(resource.compare(0, 19, "sauerract/packages/") == 0) resource.erase(0, 10);
                std::string filename;
                std::filesystem::path relative = std::filesystem::path(resource).lexically_normal();
                if(relative.is_relative() && !relative.has_root_name() && !relative.empty() && *relative.begin() != ".." &&
                   resource.find(':') == std::string::npos)
                {
                    if(*relative.begin() == "packages") relative = relative.lexically_relative("packages");
                    filename = "sauerract/packages/" + relative.generic_string();
                }
                else
                {
                    uint64_t namehash = hashbytes(fnvoffset, resource.data(), resource.size());
                    defformatstring(hex, "%08x%08x", uint(namehash >> 32), uint(namehash));
                    filename = std::string("sauerract/cache/") + hex;
                }
                // Preserve the source extension so brick.png and brick.jpg have distinct caches.
                defformatstring(suffix, ".%08x%08x.acm", uint(settingshash >> 32), uint(settingshash));
                return filename + suffix;
            }

            static bool acmdata(FILE *file, uint *words, size_t count, bool writing, uLong *checksum = NULL)
            {
                if(writing) for(size_t i = 0; i < count; ++i) words[i] = lilswap(words[i]);
                size_t transferred = writing ? fwrite(words, sizeof(uint), count, file) : fread(words, sizeof(uint), count, file);
                if(transferred != count) return false;
                if(checksum) *checksum = crc32(*checksum, reinterpret_cast<const Bytef *>(words), uInt(count*sizeof(uint)));
                if(!writing) for(size_t i = 0; i < count; ++i) words[i] = lilswap(words[i]);
                return true;
            }

            static size_t acmfilesize(size_t vertices, size_t indices)
            {
                return (11 + 3*vertices + indices)*sizeof(uint);
            }

            static bool acmpayload(FILE *file, sourcemesh &geometry, bool writing, uLong &checksum)
            {
                for(sourcemesh::vertex &vertex : geometry.vertices)
                {
                    uint words[3] = {};
                    if(writing)
                    {
                        words[0] = floatbits(vertex.uv.x);
                        words[1] = floatbits(vertex.uv.y);
                        words[2] = floatbits(vertex.height);
                    }
                    if(!acmdata(file, words, 3, writing, &checksum)) return false;
                    if(writing) continue;
                    for(uint word : words) if(word > 0x3F800000U) return false;
                    memcpy(&vertex.uv.x, words, sizeof(float));
                    memcpy(&vertex.uv.y, words + 1, sizeof(float));
                    memcpy(&vertex.height, words + 2, sizeof(float));
                }
                for(uint &index : geometry.indices)
                {
                    uint word = writing ? index : 0;
                    if(!acmdata(file, &word, 1, writing, &checksum)) return false;
                    if(!writing) index = word;
                }
                return true;
            }

            static bool validacm(sourcemesh &geometry, int width, int height)
            {
                std::vector<point> points;
                points.reserve(geometry.vertices.size());
                std::map<int, float> sides[4];
                geometry.minheight = geometry.maxheight = geometry.vertices[0].height;
                for(const sourcemesh::vertex &vertex : geometry.vertices)
                {
                    point p(int(vertex.uv.x*width + 0.5f), int(vertex.uv.y*height + 0.5f));
                    if(fabsf(vertex.uv.x - float(p.x)/width) > 1e-7f || fabsf(vertex.uv.y - float(p.y)/height) > 1e-7f) return false;
                    if((p.x == 0 || p.x == width) && !sides[p.x ? 1 : 0].emplace(p.y, vertex.height).second) return false;
                    if((p.y == 0 || p.y == height) && !sides[p.y ? 3 : 2].emplace(p.x, vertex.height).second) return false;
                    geometry.minheight = min(geometry.minheight, vertex.height);
                    geometry.maxheight = max(geometry.maxheight, vertex.height);
                    points.push_back(p);
                }
                if(sides[0].size() < 2 || sides[2].size() < 2 || sides[0] != sides[1] || sides[2] != sides[3] ||
                   sides[0].begin()->first != 0 || sides[0].rbegin()->first != height ||
                   sides[2].begin()->first != 0 || sides[2].rbegin()->first != width)
                    return false;
                int64_t totalarea = 0;
                for(size_t i = 0; i < geometry.indices.size(); i += 3)
                {
                    uint a = geometry.indices[i], b = geometry.indices[i + 1], c = geometry.indices[i + 2];
                    if(a >= points.size() || b >= points.size() || c >= points.size()) return false;
                    int area = edge(points[a], points[b], points[c]);
                    if(area <= 0) return false;
                    totalarea += area;
                }
                return totalarea == 2*int64_t(width)*height;
            }

            static uint64_t wordpair(uint low, uint high)
            {
                return uint64_t(low) | (uint64_t(high) << 32);
            }

            static bool loadacm(const sourceinput &input)
            {
                if(input.filename.empty()) return false;
                FILE *file = fopen(input.filename.c_str(), "rb");
                if(!file) return false;
                uint header[11];
                bool valid = acmdata(file, header, 11, false) && header[0] == 0x314D4341U && header[1] == acmversion &&
                             wordpair(header[2], header[3]) == input.content && wordpair(header[4], header[5]) == input.settingshash &&
                             header[6] == uint(input.width) && header[7] == uint(input.height) &&
                             header[8] >= 4 && header[8] <= uint((input.width + 1)*(input.height + 1)) &&
                             header[9] >= 6 && header[9] <= uint(input.settings.maxtriangles)*3 && header[9]%3 == 0 &&
                             header[8] <= header[9]/3 + 2;
                sourcemesh geometry;
                size_t bytes = 0;
                if(valid)
                {
                    bytes = acmfilesize(header[8], header[9]);
                    valid = fseek(file, 0, SEEK_END) == 0 && ftell(file) == long(bytes) && fseek(file, sizeof(header), SEEK_SET) == 0;
                }
                if(valid)
                {
                    geometry.vertices.resize(header[8]);
                    geometry.indices.resize(header[9]);
                    uLong checksum = 0;
                    valid = acmpayload(file, geometry, false, checksum) && checksum == header[10] && validacm(geometry, input.width, input.height);
                }
                fclose(file);
                if(!valid) return false;
                input.entry->geometry = std::move(geometry);
                input.entry->diskbytes = bytes;
                return true;
            }

            static size_t saveacm(const sourceinput &input)
            {
                if(input.filename.empty()) return 0;
                std::filesystem::path destination(input.filename);
                std::error_code error;
                std::filesystem::create_directories(destination.parent_path(), error);
                if(error) return 0;

                // Each process gets a private staging file on the destination filesystem.
                std::filesystem::path temporary = destination;
                uint64_t timestamp = SDL_GetPerformanceCounter();
                defformatstring(suffix, ".%08x%08x.tmp", uint(timestamp >> 32), uint(timestamp));
                temporary += suffix;
                if(!std::filesystem::create_directory(temporary, error)) return 0;
                std::filesystem::path staging = temporary / "mesh";
                std::string stagingname = staging.string();
                FILE *file = fopen(stagingname.c_str(), "wb");
                sourcemesh &geometry = input.entry->geometry;
                uint header[] = { 0x314D4341U, acmversion, uint(input.content), uint(input.content >> 32), uint(input.settingshash),
                                  uint(input.settingshash >> 32), uint(input.width), uint(input.height), uint(geometry.vertices.size()),
                                  uint(geometry.indices.size()), 0 };
                bool written = false;
                if(file)
                {
                    uLong checksum = 0;
                    written = acmdata(file, header, 11, true) && acmpayload(file, geometry, true, checksum) &&
                              fseek(file, 10*sizeof(uint), SEEK_SET) == 0;
                    uint word = uint(checksum);
                    written = written && acmdata(file, &word, 1, true);
                    written = fclose(file) == 0 && written;
                }
                if(written)
                {
#ifdef WIN32
                    written = MoveFileExA(stagingname.c_str(), input.filename.c_str(), MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH) != 0;
#else
                    written = rename(stagingname.c_str(), input.filename.c_str()) == 0;
#endif
                }
                std::filesystem::remove(staging, error);
                std::filesystem::remove(temporary, error);
                return written ? acmfilesize(geometry.vertices.size(), geometry.indices.size()) : 0;
            }
            static void pruneacmcache()
            {
                size_t memory = 0;
                std::vector<decltype(sourcecache)::iterator> evictable;
                for(auto entry = sourcecache.begin(); entry != sourcecache.end(); ++entry)
                {
                    memory += entry->second->geometry.memoryusage();
                    if(entry->second.use_count() == 1) evictable.push_back(entry);
                }
                if(memory <= sourcecachelimit) return;
                std::sort(evictable.begin(), evictable.end(), [](auto a, auto b) { return a->second->lastuse < b->second->lastuse; });
                for(auto entry : evictable)
                {
                    if(memory <= sourcecachelimit) break;
                    memory -= entry->second->geometry.memoryusage();
                    sourcecache.erase(entry);
                }
            }

            static void reportacmstatistics()
            {
                size_t vertices = 0, triangles = 0, sourcebytes = 0, diskbytes = 0, transformedbytes = 0, gpubytes = 0;
                for(const auto &entry : sourcecache)
                {
                    const sourcemesh &mesh = entry.second->geometry;
                    vertices += mesh.vertices.size();
                    triangles += mesh.indices.size()/3;
                    sourcebytes += mesh.memoryusage();
                }
                for(const auto &file : buildstats.files) diskbytes += file.second;
                for(const auto &region : regioncaches)
                {
                    const regioncache &cache = region.second;
                    gpubytes += size_t(cache.adaptivevertices)*sizeof(::vertex) + size_t(cache.indexcapacity)*sizeof(uint);
                    for(const cachedelement &element : cache.elements)
                        transformedbytes += (element.adaptiveindices.capacity() + element.originalindices.capacity())*sizeof(uint);
                }
                conoutf(CON_INFO, "adaptive ACM: %u heightmaps, %u mesh keys, %u hits, %u misses, %u HMM jobs", uint(buildstats.heightmaps.size()),
                        uint(buildstats.files.size()), uint(buildstats.hits), uint(buildstats.misses), uint(buildstats.jobs));
                conoutf(CON_INFO, "adaptive ACM: %u resident meshes, %u source vertices, %u source triangles, %.3f MiB disk, %.3f MiB source RAM",
                        uint(sourcecache.size()), uint(vertices), uint(triangles), diskbytes/1048576.0, sourcebytes/1048576.0);
                conoutf(CON_INFO, "adaptive ACM: %.3f MiB transformed RAM, %.3f MiB peak projection data, %.3f MiB region GPU",
                        (transformedbytes + gpubytes)/1048576.0, buildstats.peakprojection/1048576.0, gpubytes/1048576.0);
                conoutf(CON_INFO, "adaptive ACM: %u ms loading, %u ms HMM, %u ms total build",
                        buildstats.loading, buildstats.generating, buildstats.elapsed);
            }

            struct hmmworker
            {
                std::atomic<size_t> next{0}, processed{0};
                std::atomic<bool> canceled{false};

                static int run(void *data)
                {
                    hmmworker &work = *static_cast<hmmworker *>(data);
                    while(!work.canceled)
                    {
                        size_t index = work.next.fetch_add(1);
                        if(index >= sourceinputs.size()) break;
                        sourceinput &input = sourceinputs[index];
                        heightfield field = imagefield(input.samples.data(), input.width, input.height, input.width, 1);
                        std::vector<uchar>().swap(input.samples);
                        input.entry->stoppedby = generatesource(field, input.settings, input.entry->geometry, &work.canceled);
                        ++work.processed;
                    }
                    return 0;
                }
            };

            static void generateheightmaps()
            {
                if(sourceinputs.empty()) return;
                uint started = SDL_GetTicks();
                int count = min(max(adaptivemeshthreads ? adaptivemeshthreads : numcpus, 1), int(sourceinputs.size()));
                size_t maxsamples = 0;
                for(const sourceinput &input : sourceinputs) maxsamples = max(maxsamples, input.samples.size());
                count = min(count, int(max(size_t(1), (size_t(256) << 20)/(16*maxsamples))));
                hmmworker work;
                if(count <= 1) hmmworker::run(&work);
                else
                {
                    std::vector<SDL_Thread *> threads;
                    loopi(count) if(SDL_Thread *thread = SDL_CreateThread(hmmworker::run, "adaptive HMM bake", &work)) threads.push_back(thread);
                    if(threads.empty()) hmmworker::run(&work);
                    else while(work.processed < sourceinputs.size())
                    {
                        size_t processed = work.processed;
                        defformatstring(text, "triangulating heightmaps: %d of %d", int(processed), int(sourceinputs.size()));
                        renderprogress(processed/float(sourceinputs.size()), text);
                        if(interceptkey(SDLK_ESCAPE))
                        {
                            work.canceled = bakecanceled = true;
                            break;
                        }
                        SDL_Delay(25);
                    }
                    for(SDL_Thread *thread : threads) SDL_WaitThread(thread, NULL);
                }
                buildstats.jobs += work.processed;
                buildstats.generating += SDL_GetTicks() - started;

                for(sourceinput &input : sourceinputs)
                {
                    if(!input.entry->geometry.indices.empty())
                    {
                        input.entry->diskbytes = saveacm(input);
                        if(!input.entry->diskbytes && !input.filename.empty() && adaptivemeshdebug)
                            conoutf(CON_WARN, "adaptive ACM: could not save %s", input.filename.c_str());
                        buildstats.files[input.keyname] = input.entry->diskbytes;
                    }
                    else if(bakecanceled) sourcecache.erase(input.keyname);
                }
                sourceinputs.clear();
                queuedbytes = 0;
            }

            static bool validheightmap(const ImageData &image)
            {
                return image.data && !image.compressed && validheightmap(image.w, image.h) && image.bpp > 0;
            }

            static std::shared_ptr<sourceentry> resolvesourcemesh(const std::string &name, const ImageData &image)
            {
                size_t separator = !name.empty() && name[0] == '<' ? name.find_last_of('>') + 1 : 0;
                std::string resource = name.substr(separator);
                options settings = currentoptions();
                uint64_t settingshash = hashword(fnvoffset, samplingversion);
                settingshash = hashword(settingshash, floatbits(settings.maxerror));
                settingshash = hashword(settingshash, floatbits(settings.filter));
                settingshash = hashword(settingshash, uint(settings.maxtriangles));
                settingshash = hashbytes(settingshash, name.data(), separator);
                std::string filename = acmfilename(resource, settingshash);
                std::string resolved;
                if(filename.size() + strlen(homedir) < MAXSTRLEN)
                {
                    string native;
                    copystring(native, filename.c_str());
                    resolved = findfile(path(native), "wb");
                }
                buildstats.heightmaps.insert(resource);

                uint started = SDL_GetTicks();
                uint64_t content = hashword(hashword(fnvoffset, uint(image.w)), uint(image.h));
                std::vector<uchar> samples(size_t(image.w)*image.h);
                int pitch = image.pitch > 0 ? image.pitch : image.w*image.bpp;
                loop(y, image.h)
                {
                    const uchar *row = image.data + size_t(y)*pitch;
                    uchar *target = samples.data() + size_t(y)*image.w;
                    loop(x, image.w) target[x] = row[x*image.bpp];
                    content = hashbytes(content, target, image.w);
                }

                auto found = sourcecache.find(filename);
                std::shared_ptr<sourceentry> entry;
                if(found != sourcecache.end() && found->second->content == content)
                {
                    entry = found->second;
                    ++buildstats.hits;
                }
                else
                {
                    entry = std::make_shared<sourceentry>(content);
                    sourcecache[filename] = entry;
                    sourceinput input{ entry, filename, resolved, content, settingshash, image.w, image.h, settings, {} };
                    if(loadacm(input)) ++buildstats.hits;
                    else
                    {
                        ++buildstats.misses;
                        queuedbytes += samples.size();
                        input.samples = std::move(samples);
                        sourceinputs.push_back(std::move(input));
                    }
                }
                buildstats.files[filename] = entry->diskbytes;
                entry->lastuse = ++sourceclock;
                sourcesbyname[name] = entry;
                buildstats.loading += SDL_GetTicks() - started;
                return entry;
            }

            static std::shared_ptr<sourceentry> preparesourcemesh(const std::string &name, const Slot *slot = NULL, const Slot::Tex *tex = NULL)
            {
                if(failedsources.count(name)) return NULL;
                auto alias = sourcesbyname.find(name);
                if(alias != sourcesbyname.end())
                {
                    if(auto entry = alias->second.lock())
                    {
                        entry->lastuse = ++sourceclock;
                        ++buildstats.hits;
                        return entry;
                    }
                }

                uint started = SDL_GetTicks();
                ImageData image;
                bool loaded = slot ? loadtexturedata(*slot, *tex, image, false) : loadtexturedata(name.c_str(), image, false);
                buildstats.loading += SDL_GetTicks() - started;
                if(!loaded || !validheightmap(image))
                {
                    failedsources.insert(name);
                    return NULL;
                }
                auto entry = resolvesourcemesh(name, image);
                image.cleanup();
                if(queuedbytes >= inputqueuelimit) generateheightmaps();
                return entry;
            }

            static void preparevslot(const VSlot &vslot)
            {
                if(bakecanceled || regionsources.count(&vslot)) return;
                std::shared_ptr<const sourcemesh> geometry;
                if(supportedmaterial(vslot))
                {
                    const Slot &slot = *vslot.slot;
                    const Slot::Tex &tex = slot.sts[depthtexture(slot)];
                    auto entry = preparesourcemesh(materialfilename(slot, tex), &slot, &tex);
                    if(entry) geometry = std::shared_ptr<const sourcemesh>(entry, &entry->geometry);
                }
                regionsources.emplace(&vslot, std::move(geometry));
            }

            static const VSlot *projectionvslot(const VSlot &vslot, const VSlot *other, int layermask, int *reason = NULL)
            {
                const VSlot *base, *layer;
                materiallayers(vslot, other, layermask, base, layer);
                int basereason = worldstatistics::REASON_NONE, layerreason = worldstatistics::REASON_NONE;
                const VSlot *candidates[] = { base, layer };
                int *reasons[] = { &basereason, &layerreason };
                loopi(2)
                {
                    const VSlot *candidate = candidates[i];
                    if(!candidate || !supportedmaterial(*candidate, reasons[i])) continue;
                    auto found = regionsources.find(candidate);
                    if(found != regionsources.end() && found->second && !found->second->indices.empty()) return candidate;
                    *reasons[i] = worldstatistics::REASON_HEIGHTMAP_LOAD;
                }
                if(reason) *reason = layer && basereason == worldstatistics::REASON_NO_HEIGHTMAP ? layerreason : basereason;
                return NULL;
            }
            struct clipvertex
            {
                vec2 uv;
                float height;

                clipvertex() : height(0) {}
                clipvertex(const vec2 &uv, float height) : uv(uv), height(height) {}
            };

            struct projectedkey
            {
                int64_t position[3], normal[3], uv[2];

                projectedkey(const vec &position, const vec &normal, const vec2 &texcoord)
                {
                    loopk(3)
                    {
                        this->position[k] = int64_t(floor(position[k]*4096.0f + 0.5f));
                        this->normal[k] = int64_t(floor(normal[k]*1048576.0f + 0.5f));
                    }
                    uv[0] = int64_t(floor(texcoord.x*1048576.0f + 0.5f));
                    uv[1] = int64_t(floor(texcoord.y*1048576.0f + 0.5f));
                }

                bool operator<(const projectedkey &other) const
                {
                    loopk(3) if(position[k] != other.position[k]) return position[k] < other.position[k];
                    loopk(3) if(normal[k] != other.normal[k]) return normal[k] < other.normal[k];
                    if(uv[0] != other.uv[0]) return uv[0] < other.uv[0];
                    return uv[1] < other.uv[1];
                }
            };

            static float uvarea(const vec2 &a, const vec2 &b, const vec2 &c)
            {
                return (b.x - a.x)*(c.y - a.y) - (b.y - a.y)*(c.x - a.x);
            }

            static bool insideedge(const vec2 &p, const vec2 &a, const vec2 &b, float winding)
            {
                return uvarea(a, b, p)*winding >= -1e-7f;
            }

            static clipvertex edgeintersection(const clipvertex &a, const clipvertex &b, const vec2 &c, const vec2 &d)
            {
                vec2 ab = vec2(b.uv).sub(a.uv), cd = vec2(d).sub(c);
                float denominator = ab.x*cd.y - ab.y*cd.x;
                float amount = 0.0f;
                if(fabsf(denominator) > 1e-12f)
                {
                    vec2 ca = vec2(c).sub(a.uv);
                    amount = clamp((ca.x*cd.y - ca.y*cd.x)/denominator, 0.0f, 1.0f);
                }
                return clipvertex(vec2(a.uv).add(vec2(ab).mul(amount)), a.height + (b.height - a.height)*amount);
            }

            static void clipedge(std::vector<clipvertex> &polygon, std::vector<clipvertex> &output, const vec2 &a, const vec2 &b, float winding)
            {
                if(polygon.empty()) return;
                output.clear();
                clipvertex previous = polygon.back();
                bool previousinside = insideedge(previous.uv, a, b, winding);
                for(size_t i = 0; i < polygon.size(); ++i)
                {
                    const clipvertex &current = polygon[i];
                    bool currentinside = insideedge(current.uv, a, b, winding);
                    if(currentinside != previousinside) output.push_back(edgeintersection(previous, current, a, b));
                    if(currentinside) output.push_back(current);
                    previous = current;
                    previousinside = currentinside;
                }
                polygon.swap(output);
            }

            static vec decodednormal(const bvec4 &normal)
            {
                return bvec(normal).tonormal();
            }

            static bool barycentric(const vec2 &point, const vec2 *triangle, vec &weights)
            {
                float area = uvarea(triangle[0], triangle[1], triangle[2]);
                if(fabsf(area) <= 1e-10f) return false;
                weights.x = uvarea(triangle[1], triangle[2], point)/area;
                weights.y = uvarea(triangle[2], triangle[0], point)/area;
                weights.z = 1.0f - weights.x - weights.y;
                return true;
            }

            static void generateframes(std::vector<::vertex> &vertices, const std::vector<uint> &indices)
            {
                std::vector<vec> normals(vertices.size(), vec(0, 0, 0)), tangents(vertices.size(), vec(0, 0, 0)),
                                 bitangents(vertices.size(), vec(0, 0, 0));
                for(size_t i = 0; i + 2 < indices.size(); i += 3)
                {
                    uint ia = indices[i], ib = indices[i + 1], ic = indices[i + 2];
                    const ::vertex &a = vertices[ia], &b = vertices[ib], &c = vertices[ic];
                    vec edge0 = vec(b.pos).sub(a.pos), edge1 = vec(c.pos).sub(a.pos), normal;
                    normal.cross(edge0, edge1);
                    normals[ia].add(normal); normals[ib].add(normal); normals[ic].add(normal);
                    vec2 uv0(b.tc.x - a.tc.x, b.tc.y - a.tc.y), uv1(c.tc.x - a.tc.x, c.tc.y - a.tc.y);
                    float determinant = uv0.x*uv1.y - uv0.y*uv1.x;
                    if(fabsf(determinant) <= 1e-12f) continue;
                    float inverse = 1.0f/determinant;
                    vec tangent = vec(edge0).mul(uv1.y).sub(vec(edge1).mul(uv0.y)).mul(inverse);
                    vec bitangent = vec(edge1).mul(uv0.x).sub(vec(edge0).mul(uv1.x)).mul(inverse);
                    tangents[ia].add(tangent); tangents[ib].add(tangent); tangents[ic].add(tangent);
                    bitangents[ia].add(bitangent); bitangents[ib].add(bitangent); bitangents[ic].add(bitangent);
                }
                for(size_t i = 0; i < vertices.size(); ++i)
                {
                    vec normal = normals[i].squaredlen() > 1e-20f ? normals[i].normalize() : vec(0, 0, 1);
                    vec tangent = tangents[i].project(normal);
                    if(tangent.squaredlen() <= 1e-20f) tangent.orthogonal(normal);
                    tangent.normalize();
                    vec bitangent;
                    bitangent.cross(normal, tangent);
                    vertices[i].norm = bvec(normal);
                    vertices[i].tangent = bvec4(bvec(tangent), bitangent.dot(bitangents[i]) < 0.0f ? 0 : 255);
                }
            }

            static bool displacementparams(const VSlot &vslot, float &scale, float &bias)
            {
                if(!supportedmaterial(vslot)) return false;
                const Slot &slot = *vslot.slot;
                Texture *diffuse = diffusetexture(slot);
                const float *parallax = findmaterialparam(slot, vslot, "parallaxscale"), *tessscale = findmaterialparam(slot, vslot, "tessscale");
                if(!diffuse || !parallax) return false;
                float worldperuv = vslot.scale*(diffuse->xs + diffuse->ys)/(2.0f*TEX_SCALE);
                if(tessscale) worldperuv *= max(tessscale[0], 0.0f);
                scale = parallax[0]*worldperuv;
                bias = parallax[1]*worldperuv;
                return finitefloat(scale) && finitefloat(bias);
            }

            static vec2 materialuv(const VSlot &vslot, const vec &position, int dimension)
            {
                vec4 sgen, tgen;
                calctexgen(vslot, dimension, sgen, tgen);
                return vec2(sgen.dot(position), tgen.dot(position));
            }

            static bool closeuv(const vec2 &a, const vec2 &b)
            {
                return fabsf(a.x - b.x) <= 1e-5f && fabsf(a.y - b.y) <= 1e-5f;
            }

            static bool pointonsegment(const vec &point, const vec &a, const vec &b)
            {
                vec edge = vec(b).sub(a), relative = vec(point).sub(a);
                float length = edge.squaredlen();
                if(length <= 1e-12f) return point.dist(a) <= 1e-5f;
                float amount = relative.dot(edge)/length;
                if(amount < -1e-5f || amount > 1.00001f) return false;
                vec closest = vec(a).add(edge.mul(clamp(amount, 0.0f, 1.0f)));
                return point.squaredist(closest) <= max(length*1e-10f, 1e-10f);
            }

            static bool attenuatededge(const vec &a, const vec &b)
            {
                std::map<boundarykey, boundaryinfo>::const_iterator found = worldboundaries.find(boundarykey(a, b));
                return found != worldboundaries.end() && found->second.policy == BOUNDARY_ATTENUATE;
            }

            static bool constrainvertex(vec &position, const ::vertex *const *source)
            {
                loopk(3)
                {
                    const vec &a = source[k]->pos, &b = source[(k + 1)%3]->pos;
                    if(!attenuatededge(a, b) || !pointonsegment(position, a, b)) continue;
                    vec edge = vec(b).sub(a);
                    float length = edge.squaredlen();
                    if(length > 1e-12f)
                    {
                        float amount = clamp(vec(position).sub(a).dot(edge)/length, 0.0f, 1.0f);
                        amount = floorf(amount*1048576.0f + 0.5f)/1048576.0f;
                        position = vec(a).add(edge.mul(amount));
                    }
                    else position = a;
                    return true;
                }
                return false;
            }

            static bool previewmesh(const heightfield &field, const options &settings, const sourcemesh &source, stopreason stopped,
                                    uint start, mesh &output, statistics *stats)
            {
                output.clear();
                int width = field.width - 1, height = field.height - 1;
                output.width = field.width;
                output.height = field.height;
                output.seamlessx = output.seamlessy = true;
                output.minheight = source.minheight;
                output.maxheight = source.maxheight;
                float minz = source.minheight*settings.displacementscale, maxz = source.maxheight*settings.displacementscale;
                output.mindisplacement = min(minz, maxz);
                output.maxdisplacement = max(minz, maxz);
                float extent = float(max(width, height));
                output.vertices.reserve(source.vertices.size());
                for(const sourcemesh::vertex &input : source.vertices)
                {
                    vertex v;
                    v.height = input.height;
                    v.texcoord = input.uv;
                    v.position = vec(input.uv.x*width/extent, (1.0f - input.uv.y)*height/extent, input.height*settings.displacementscale);
                    output.vertices.push_back(v);
                }
                output.indices = source.indices;
                evaluatemesh(field, output);
                generatenormals(output);

                statistics result;
                result.width = width;
                result.height = height;
                result.generationmillis = SDL_GetTicks() - start;
                result.vertices = int(output.vertices.size());
                result.triangles = int(output.indices.size()/3);
                result.memorybytes = output.memoryusage();
                result.maxerror = output.maxerror;
                result.averageerror = output.averageerror;
                result.minheight = output.minheight;
                result.maxheight = output.maxheight;
                result.mindisplacement = output.mindisplacement;
                result.maxdisplacement = output.maxdisplacement;
                result.seamlessx = result.seamlessy = true;
                bool valid = output.valid();
                if(stopped == STOP_INVALID_INPUT && valid)
                    stopped = output.maxerror == 0 ? STOP_EXACT : (output.maxerror <= settings.maxerror ? STOP_ERROR : STOP_TRIANGLE_BUDGET);
                result.stoppedby = valid ? stopped : STOP_INVALID_INPUT;
                if(stats) *stats = result;
                return valid;
            }

            static bool inspectheightmap(const char *filename, const ImageData &image)
            {
                if(!validheightmap(image))
                {
                    conoutf(CON_ERROR, "adaptive mesh: unable to read heightmap %s", filename);
                    return false;
                }
                uint start = SDL_GetTicks();
                bool canceled = bakecanceled;
                bakecanceled = false;
                auto entry = resolvesourcemesh(filename, image);
                generateheightmaps();
                bakecanceled = canceled;
                if(entry->geometry.indices.empty()) return false;

                options settings = currentoptions();
                int pitch = image.pitch > 0 ? image.pitch : image.w*image.bpp;
                heightfield field = imagefield(image.data, image.w, image.h, pitch, image.bpp);
                prepareperiodicfield(field, settings.filter);
                if(!previewmesh(field, settings, entry->geometry, entry->stoppedby, start, inspectedmesh, &inspectedstats)) return false;
                printstatistics(inspectedstats);
                pruneacmcache();
                return true;
            }

            static bool generatefile(const char *filename)
            {
                ImageData image;
                return loadtexturedata(filename, image) && inspectheightmap(filename, image);
            }

            static bool generatematerial(int vslotindex)
            {
                if(!::adaptivemesh)
                {
                    conoutf(CON_ERROR, "adaptive mesh: backend is disabled (set adaptivemesh 1)");
                    return false;
                }
                if(!vslots.inrange(vslotindex))
                {
                    conoutf(CON_ERROR, "adaptive mesh: invalid vslot %d", vslotindex);
                    return false;
                }
                VSlot &vslot = lookupvslot(vslotindex, true);
                if(!vslot.slot) return false;
                const Slot &slot = *vslot.slot;
                int depthindex = depthtexture(slot);
                if(depthindex < 0)
                {
                    conoutf(CON_ERROR, "adaptive mesh: vslot %d has no displacement heightmap", vslotindex);
                    return false;
                }
                const Slot::Tex &tex = slot.sts[depthindex];
                ImageData image;
                return loadtexturedata(slot, tex, image) && inspectheightmap(materialfilename(slot, tex).c_str(), image);
            }

            static void exportobj(const char *filename)
            {
                if(inspectedmesh.indices.empty())
                {
                    conoutf(CON_ERROR, "adaptive mesh: no inspected mesh to export");
                    return;
                }
                stream *file = openfile(filename, "w");
                if(!file)
                {
                    conoutf(CON_ERROR, "adaptive mesh: unable to open %s", filename);
                    return;
                }
                for(size_t i = 0; i < inspectedmesh.vertices.size(); ++i)
                {
                    const vertex &v = inspectedmesh.vertices[i];
                    file->printf("v %.9g %.9g %.9g\n", v.position.x, v.position.y, v.position.z);
                }
                for(size_t i = 0; i < inspectedmesh.vertices.size(); ++i)
                {
                    const vertex &v = inspectedmesh.vertices[i];
                    file->printf("vt %.9g %.9g\n", v.texcoord.x, 1.0f - v.texcoord.y);
                }
                for(size_t i = 0; i < inspectedmesh.vertices.size(); ++i)
                {
                    const vertex &v = inspectedmesh.vertices[i];
                    file->printf("vn %.9g %.9g %.9g\n", v.normal.x, v.normal.y, v.normal.z);
                }
                loopi(int(inspectedmesh.indices.size()/3))
                {
                    uint a = inspectedmesh.indices[i*3] + 1, b = inspectedmesh.indices[i*3 + 1] + 1, c = inspectedmesh.indices[i*3 + 2] + 1;
                    file->printf("f %u/%u/%u %u/%u/%u %u/%u/%u\n", a, a, a, b, b, b, c, c, c);
                }
                delete file;
                conoutf(CON_INFO, "adaptive mesh: exported %s", filename);
            }
        }

        options::options() : maxerror(0.002f), filter(0), displacementscale(1), maxtriangles(8192) {}

        mesh::mesh() { clear(); }

        void mesh::clear()
        {
            width = height = 0;
            seamlessx = seamlessy = false;
            minheight = maxheight = mindisplacement = maxdisplacement = maxerror = averageerror = 0;
            vertices.clear();
            indices.clear();
            triangleerrors.clear();
        }

        size_t mesh::memoryusage() const
        {
            return vertices.size()*sizeof(vertex) + indices.size()*sizeof(uint) + triangleerrors.size()*sizeof(float);
        }

        bool mesh::valid() const
        {
            if(width < 2 || height < 2 || indices.size()%3 || triangleerrors.size() != indices.size()/3) return false;
            if(!finitefloat(minheight) || !finitefloat(maxheight) || !finitefloat(mindisplacement) ||
               !finitefloat(maxdisplacement) || !finitefloat(maxerror) || !finitefloat(averageerror)) return false;
            for(size_t i = 0; i < vertices.size(); ++i)
            {
                const vertex &v = vertices[i];
                if(!finitefloat(v.position.x) || !finitefloat(v.position.y) || !finitefloat(v.position.z) ||
                   !finitefloat(v.normal.x) || !finitefloat(v.normal.y) || !finitefloat(v.normal.z) ||
                   !finitefloat(v.texcoord.x) || !finitefloat(v.texcoord.y) || !finitefloat(v.height) || !finitefloat(v.error) ||
                   v.texcoord.x < 0 || v.texcoord.x > 1 || v.texcoord.y < 0 || v.texcoord.y > 1 || v.error < 0) return false;
            }
            for(size_t i = 0; i < triangleerrors.size(); ++i) if(!finitefloat(triangleerrors[i]) || triangleerrors[i] < 0) return false;
            loopi(int(indices.size()/3))
            {
                uint a = indices[i*3], b = indices[i*3 + 1], c = indices[i*3 + 2];
                if(a >= vertices.size() || b >= vertices.size() || c >= vertices.size() || a == b || b == c || c == a) return false;
                vec ab = vec(vertices[b].position).sub(vertices[a].position), ac = vec(vertices[c].position).sub(vertices[a].position), cross;
                cross.cross(ab, ac);
                if(cross.squaredlen() <= 1e-20f || cross.z <= 0) return false;
            }
            return true;
        }

        statistics::statistics()
            : width(0), height(0), generationmillis(0), vertices(0), triangles(0), memorybytes(0), maxerror(0), averageerror(0), minheight(0),
              maxheight(0), mindisplacement(0), maxdisplacement(0), seamlessx(false), seamlessy(false), stoppedby(STOP_INVALID_INPUT)
        {}

        bool generate(const float *heights, int width, int height, const options &settings, mesh &output, statistics *stats)
        {
            uint start = SDL_GetTicks();
            output.clear();
            if(stats) *stats = statistics();
            if(!heights || !validheightmap(width, height) || settings.maxtriangles < 2 || uint(settings.maxtriangles) > maxsourcetriangles ||
               !finitefloat(settings.maxerror) || !finitefloat(settings.filter) || !finitefloat(settings.displacementscale) ||
               settings.maxerror < 0 || settings.filter < 0 || settings.filter > 8)
                return false;

            heightfield field = periodicfield(width, height);
            loop(y, height) loop(x, width)
            {
                float sample = heights[size_t(y)*width + x];
                if(!finitefloat(sample)) return false;
                field.values[size_t(y)*field.width + x] = clamp(sample, 0.0f, 1.0f);
            }

            sourcemesh source;
            stopreason stopped = generatesource(field, settings, source);
            if(stopped == STOP_INVALID_INPUT) return false;
            return previewmesh(field, settings, source, stopped, start, output, stats);
        }

        bool generate(const ImageData &image, const options &settings, mesh &output, statistics *stats)
        {
            if(!image.data || image.compressed || !validheightmap(image.w, image.h) || image.bpp < 1)
            {
                output.clear();
                if(stats) *stats = statistics();
                return false;
            }
            std::vector<float> heights(size_t(image.w)*image.h);
            int pitch = image.pitch > 0 ? image.pitch : image.w*image.bpp;
            loop(y, image.h)
            {
                const uchar *source = image.data + y*pitch;
                loop(x, image.w) heights[y*image.w + x] = source[x*image.bpp]/255.0f;
            }
            return generate(heights.data(), image.w, image.h, settings, output, stats);
        }

        void invalidate()
        {
            sourcesbyname.clear();
            failedsources.clear();
        }

        bool conforming()
        {
            return ::adaptivemesh != 0 && !deferred;
        }

        void defergeometry(bool defer)
        {
            deferred = defer;
        }

        void beginbuild()
        {
            invalidate();
            buildstats = cachestatistics();
            buildstats.start = SDL_GetTicks();
            builddisplacementmargin = 0;
            bakecanceled = false;
        }

        void endbuild()
        {
            buildstats.elapsed = SDL_GetTicks() - buildstats.start;
            pruneacmcache();
            if(adaptivemeshdebug && conforming()) reportacmstatistics();
        }

        void beginworld(vector<::vertex> &vertices)
        {
            loopv(vertices) vertices[i].basepos = vertices[i].pos;
            regionbasevertices = vertices.length();
            worldstats.reset();
            worldboundaries.clear();
            surfaces.clear();
            regionsources.clear();
            regionindices = 0;
        }

        void registersurface(VSlot &vslot, VSlot *layer, int layermask, const vector<::vertex> &vertices, const vector<uint> &indices)
        {
            if(!conforming() || bakecanceled || indices.empty()) return;
            surfaces.push_back({ &vslot, layer, layermask, &vertices, &indices });
        }

        static void registerboundaries(const surfaceregistration &surface)
        {
            if(surface.layermask&LAYER_BOTTOM && surface.layer) return;
            const vector<::vertex> &vertices = *surface.vertices;
            const vector<uint> &indices = *surface.indices;
            const VSlot *primary = projectionvslot(*surface.vslot, surface.layer, surface.layermask);
            boundaryincident material;
            material.source = primary ? regionsources.at(primary).get() : NULL;
            material.adaptive = primary && displacementparams(*primary, material.scale, material.bias);

            typedef std::pair<uint, uint> indexededge;
            std::map<indexededge, int> edgeuses;
            for(int i = 0; i + 2 < indices.length(); i += 3) loopk(3)
            {
                uint a = indices[i + k], b = indices[i + (k + 1)%3];
                if(a > b) swap(a, b);
                if(a != b) edgeuses[indexededge(a, b)]++;
            }
            for(std::map<indexededge, int>::const_iterator edge = edgeuses.begin(); edge != edgeuses.end(); ++edge)
            {
                if(edge->second != 1 || !vertices.inrange(size_t(edge->first.first)) || !vertices.inrange(size_t(edge->first.second))) continue;
                const ::vertex &a = vertices[edge->first.first], &b = vertices[edge->first.second];
                boundarypoint qa(a.pos), qb(b.pos);
                if(qa == qb) continue;
                boundaryincident incident = material;
                bool reversed = qb < qa;
                const ::vertex &first = reversed ? b : a, &second = reversed ? a : b;
                int dimension = clamp(int(first.tc.z), 0, 2);
                incident.uv[0] = primary ? materialuv(*primary, first.pos, dimension) : vec2(first.tc.x, first.tc.y);
                incident.uv[1] = primary ? materialuv(*primary, second.pos, dimension) : vec2(second.tc.x, second.tc.y);
                incident.normal = decodednormal(first.norm).add(decodednormal(second.norm));
                if(incident.normal.squaredlen() > 1e-20f) incident.normal.normalize();
                worldboundaries[boundarykey(a.pos, b.pos)].incidents.push_back(incident);
            }
        }

        void prepareworld()
        {
            for(const surfaceregistration &surface : surfaces)
            {
                preparevslot(*surface.vslot);
                if(surface.layer) preparevslot(*surface.layer);
            }
            generateheightmaps();
            if(bakecanceled) return;
            for(const surfaceregistration &surface : surfaces) registerboundaries(surface);
            for(std::map<boundarykey, boundaryinfo>::iterator entry = worldboundaries.begin(); entry != worldboundaries.end(); ++entry)
            {
                boundaryinfo &boundary = entry->second;
                boundary.policy = BOUNDARY_ATTENUATE;
                if(boundary.incidents.size() >= 2) worldstats.sharededges++;
                if(boundary.incidents.size() == 2)
                {
                    const boundaryincident &a = boundary.incidents[0], &b = boundary.incidents[1];
                    bool materialmatch = a.adaptive && b.adaptive && a.source == b.source && fabsf(a.scale - b.scale) <= 1e-6f &&
                                         fabsf(a.bias - b.bias) <= 1e-6f;
                    vec2 delta = vec2(a.uv[0]).sub(b.uv[0]), period(roundf(delta.x), roundf(delta.y));
                    bool uvmatch = closeuv(a.uv[0], vec2(b.uv[0]).add(period)) && closeuv(a.uv[1], vec2(b.uv[1]).add(period));
                    bool coplanar = a.normal.squaredlen() > 1e-20f && b.normal.squaredlen() > 1e-20f && a.normal.dot(b.normal) >= 0.999f;
                    if(materialmatch && uvmatch && coplanar) boundary.policy = BOUNDARY_CONTINUOUS;
                    else
                    {
                        if(!materialmatch) worldstats.materialboundaries++;
                        if(materialmatch && !uvmatch) worldstats.uvboundaries++;
                    }
                }
                if(boundary.policy == BOUNDARY_ATTENUATE) worldstats.constrainededges++;
            }
        }

        bool triangulate(VSlot &vslot, VSlot *layer, int layermask, vector<::vertex> &vertices, vector<uint> &indices,
                         vector<uint> &originalindices, int maxindices, int &debugstate)
        {
            worldstatistics &stats = worldstats;
            debugstate = DEBUG_INELIGIBLE;
            if(!conforming() || bakecanceled || indices.empty()) return false;
            maxindices = min(maxindices, int(regionindexlimit - regionindices));

            int start = getclockmillis(), originaltriangles = indices.length()/3, eligibilityreason = worldstatistics::REASON_NONE;
            stats.sourcebatches++;
            stats.surfaces += originaltriangles;
            stats.originaltriangles += originaltriangles;
            const VSlot *primary = projectionvslot(vslot, layer, layermask, &eligibilityreason);
            if(!primary)
            {
                stats.ineligiblesurfaces += originaltriangles;
                stats.reasons[eligibilityreason] += originaltriangles;
                reportbatchfailure(vslot, originaltriangles, eligibilityreason, false);
                return false;
            }

            stats.heightmappedsurfaces += originaltriangles;
            float amplitudescale, amplitudebias;
            if(!displacementparams(*primary, amplitudescale, amplitudebias))
            {
                stats.failedsurfaces += originaltriangles;
                stats.reasons[worldstatistics::REASON_NO_DISPLACEMENT] += originaltriangles;
                debugstate = DEBUG_FAILED;
                reportbatchfailure(*primary, originaltriangles, worldstatistics::REASON_NO_DISPLACEMENT, true);
                return false;
            }

            const sourcemesh &geometry = *regionsources.at(primary);
            std::vector<::vertex> projectedvertices;
            std::vector<uint> projectedindices;
            std::vector<uint> fallbackindices;
            std::map<projectedkey, uint> vertexmap;
            std::vector<clipvertex> polygon, scratch;
            std::vector<uint> polygonindices;
            std::vector<bool> polygonconstraints;
            int sourceindices = indices.length();
            uint64_t remainingvisits = trianglevisitlimit;
            int appliedsources = 0, failedsources = 0;

            for(int sourceindex = 0; sourceindex < originaltriangles; ++sourceindex)
            {
                int sourceoffset = sourceindex*3, failurereason = worldstatistics::REASON_NONE;
                size_t remainingindices = sourceindices - sourceoffset - 3;
                size_t vertexstart = projectedvertices.size(), indexstart = projectedindices.size();
                int constrainedstart = stats.constrainedvertices, transitionstart = stats.transitiontriangles;
                std::vector<projectedkey> addedkeys;
                vec2 uvmin(0, 0), uvmax(0, 0);

                if(!vertices.inrange(size_t(indices[sourceoffset])) || !vertices.inrange(size_t(indices[sourceoffset + 1])) ||
                   !vertices.inrange(size_t(indices[sourceoffset + 2])))
                    failurereason = worldstatistics::REASON_INVALID_UV;

                const ::vertex *source[3] = { NULL, NULL, NULL };
                vec2 sourceuv[3];
                if(failurereason == worldstatistics::REASON_NONE)
                {
                    loopk(3) source[k] = &vertices[indices[sourceoffset + k]];
                    int dimension = clamp(int(source[0]->tc.z), 0, 2);
                    loopk(3) sourceuv[k] = materialuv(*primary, source[k]->pos, dimension);
                    float area = uvarea(sourceuv[0], sourceuv[1], sourceuv[2]);
                    loopk(3) if(!finitefloat(sourceuv[k].x) || !finitefloat(sourceuv[k].y) ||
                               fabsf(sourceuv[k].x) > (1 << 20) || fabsf(sourceuv[k].y) > (1 << 20))
                        failurereason = worldstatistics::REASON_INVALID_UV;
                    if(!finitefloat(area) || fabsf(area) <= 1e-10f) failurereason = worldstatistics::REASON_INVALID_UV;
                }

                if(failurereason == worldstatistics::REASON_NONE)
                {
                    uvmin = uvmax = sourceuv[0];
                    loopk(3) { uvmin.min(sourceuv[k]); uvmax.max(sourceuv[k]); }
                    float area = uvarea(sourceuv[0], sourceuv[1], sourceuv[2]), winding = area < 0.0f ? -1.0f : 1.0f;
                    int minx = int(floorf(uvmin.x)), maxx = max(int(ceilf(uvmax.x)) - 1, int(floorf(uvmin.x))),
                        miny = int(floorf(uvmin.y)), maxy = max(int(ceilf(uvmax.y)) - 1, int(floorf(uvmin.y)));

                    uint64_t tiles = uint64_t(maxx - minx + 1)*(maxy - miny + 1), meshtriangles = geometry.indices.size()/3;
                    if(tiles > remainingvisits/meshtriangles) failurereason = worldstatistics::REASON_INDEX_LIMIT;
                    else remainingvisits -= tiles*meshtriangles;

                    for(int tiley = miny; tiley <= maxy && failurereason == worldstatistics::REASON_NONE; ++tiley)
                        for(int tilex = minx; tilex <= maxx && failurereason == worldstatistics::REASON_NONE; ++tilex)
                            for(size_t meshindex = 0; meshindex + 2 < geometry.indices.size(); meshindex += 3)
                            {
                                polygon.clear();
                                loopk(3)
                                {
                                    const sourcemesh::vertex &input = geometry.vertices[geometry.indices[meshindex + k]];
                                    polygon.push_back(clipvertex(vec2(input.uv).add(vec2(float(tilex), float(tiley))), input.height));
                                }
                                loopk(3)
                                {
                                    clipedge(polygon, scratch, sourceuv[k], sourceuv[(k + 1)%3], winding);
                                    if(polygon.size() < 3) break;
                                }
                                if(polygon.size() < 3) continue;

                                polygonindices.clear();
                                polygonconstraints.clear();
                                for(size_t polygonindex = 0; polygonindex < polygon.size(); ++polygonindex)
                                {
                                    const clipvertex &clipped = polygon[polygonindex];
                                    vec weights;
                                    if(!barycentric(clipped.uv, sourceuv, weights))
                                    {
                                        failurereason = worldstatistics::REASON_INVALID_UV;
                                        break;
                                    }
                                    ::vertex output;
                                    output.pos = vec(source[0]->pos).mul(weights.x).add(vec(source[1]->pos).mul(weights.y))
                                        .add(vec(source[2]->pos).mul(weights.z));
                                    output.basepos = output.pos;
                                    bool constrained = constrainvertex(output.pos, source);
                                    vec displacementnormal = decodednormal(source[0]->norm).mul(weights.x)
                                        .add(decodednormal(source[1]->norm).mul(weights.y)).add(decodednormal(source[2]->norm).mul(weights.z));
                                    if(displacementnormal.squaredlen() <= 1e-20f)
                                        displacementnormal.cross(vec(source[1]->pos).sub(source[0]->pos), vec(source[2]->pos).sub(source[0]->pos));
                                    if(displacementnormal.squaredlen() <= 1e-20f)
                                    {
                                        failurereason = worldstatistics::REASON_DEGENERATE_NORMAL;
                                        break;
                                    }
                                    displacementnormal.normalize();
                                    float displacement = constrained ? 0.0f : clipped.height*amplitudescale + amplitudebias;
                                    output.pos.add(vec(displacementnormal).mul(displacement));
                                    output.tc = vec(source[0]->tc).mul(weights.x).add(vec(source[1]->tc).mul(weights.y))
                                        .add(vec(source[2]->tc).mul(weights.z));
                                    projectedkey key(output.pos, displacementnormal, vec2(output.tc.x, output.tc.y));
                                    std::map<projectedkey, uint>::iterator found = vertexmap.find(key);
                                    if(found != vertexmap.end())
                                    {
                                        polygonindices.push_back(found->second);
                                        polygonconstraints.push_back(constrained);
                                        continue;
                                    }
                                    if(size_t(vertices.length()) + projectedvertices.size() >= regionvertexlimit)
                                    {
                                        failurereason = worldstatistics::REASON_VERTEX_LIMIT;
                                        break;
                                    }
                                    output.norm = source[0]->norm;
                                    output.tangent = source[0]->tangent;
                                    uint outputindex = uint(projectedvertices.size());
                                    projectedvertices.push_back(output);
                                    vertexmap[key] = outputindex;
                                    addedkeys.push_back(key);
                                    polygonindices.push_back(outputindex);
                                    polygonconstraints.push_back(constrained);
                                    if(constrained) stats.constrainedvertices++;
                                }
                                if(failurereason != worldstatistics::REASON_NONE) break;
                                for(size_t polygonindex = 1; polygonindex + 1 < polygonindices.size(); ++polygonindex)
                                {
                                    uint triangle[3] = { polygonindices[0], polygonindices[polygonindex], polygonindices[polygonindex + 1] };
                                    const vec &a = projectedvertices[triangle[0]].pos, &b = projectedvertices[triangle[1]].pos,
                                              &c = projectedvertices[triangle[2]].pos;
                                    vec generatednormal, sourcenormal;
                                    generatednormal.cross(vec(b).sub(a), vec(c).sub(a));
                                    sourcenormal.cross(vec(source[1]->pos).sub(source[0]->pos), vec(source[2]->pos).sub(source[0]->pos));
                                    if(generatednormal.squaredlen() <= 1e-16f) continue;
                                    if(generatednormal.dot(sourcenormal) < 0.0f) swap(triangle[1], triangle[2]);
                                    if(projectedindices.size() + fallbackindices.size() + 3 + remainingindices > size_t(maxindices))
                                    {
                                        failurereason = worldstatistics::REASON_INDEX_LIMIT;
                                        break;
                                    }
                                    projectedindices.push_back(triangle[0]);
                                    projectedindices.push_back(triangle[1]);
                                    projectedindices.push_back(triangle[2]);
                                    if(polygonconstraints[0] || polygonconstraints[polygonindex] || polygonconstraints[polygonindex + 1])
                                        stats.transitiontriangles++;
                                }
                                if(failurereason != worldstatistics::REASON_NONE) break;
                            }
                    if(failurereason == worldstatistics::REASON_NONE && projectedindices.size() == indexstart)
                        failurereason = worldstatistics::REASON_EMPTY_PROJECTION;
                }

                if(failurereason != worldstatistics::REASON_NONE)
                {
                    for(size_t i = 0; i < addedkeys.size(); ++i) vertexmap.erase(addedkeys[i]);
                    projectedvertices.resize(vertexstart);
                    projectedindices.resize(indexstart);
                    stats.constrainedvertices = constrainedstart;
                    stats.transitiontriangles = transitionstart;
                    loopk(3) fallbackindices.push_back(indices[sourceoffset + k]);
                    stats.failedsurfaces++;
                    stats.fallbacktriangles++;
                    stats.reasons[failurereason]++;
                    failedsources++;
                    if(adaptivemeshdebug >= 2)
                        conoutf(CON_WARN, "adaptive surface: vslot %d slot %d triangle %d failed: %s, UV [%.6g %.6g]-[%.6g %.6g]",
                                primary->index, primary->slot ? primary->slot->index : -1, sourceindex, reasonname(failurereason),
                                uvmin.x, uvmin.y, uvmax.x, uvmax.y);
                }
                else
                {
                    appliedsources++;
                    stats.adaptedsurfaces++;
                    if(adaptivemeshdebug >= 2)
                    {
                        const vec &first = projectedvertices[projectedindices[indexstart]].pos;
                        vec projectedmin(first), projectedmax(first);
                        for(size_t i = indexstart + 1; i < projectedindices.size(); ++i)
                        {
                            projectedmin.min(projectedvertices[projectedindices[i]].pos);
                            projectedmax.max(projectedvertices[projectedindices[i]].pos);
                        }
                        conoutf(CON_INFO, "adaptive surface: vslot %d slot %d triangle %d applied, UV [%.6g %.6g]-[%.6g %.6g], "
                                "bounds [%.6g %.6g %.6g]-[%.6g %.6g %.6g], %d triangles", primary->index,
                                primary->slot ? primary->slot->index : -1, sourceindex, uvmin.x, uvmin.y, uvmax.x,
                                uvmax.y, projectedmin.x, projectedmin.y, projectedmin.z, projectedmax.x, projectedmax.y, projectedmax.z,
                                int((projectedindices.size() - indexstart)/3));
                    }
                }
            }

            size_t workingbytes = projectedvertices.capacity()*sizeof(::vertex) +
                                  (projectedindices.capacity() + fallbackindices.capacity())*sizeof(uint);
            buildstats.peakprojection = max(buildstats.peakprojection, workingbytes);
            if(!appliedsources)
            {
                debugstate = DEBUG_FAILED;
                return false;
            }
            if(projectedindices.size() + fallbackindices.size() > size_t(maxindices) ||
               vertices.length() + projectedvertices.size() > INT_MAX)
            {
                int reason = projectedindices.size() + fallbackindices.size() > size_t(maxindices) ? worldstatistics::REASON_INDEX_LIMIT :
                             worldstatistics::REASON_VERTEX_LIMIT;
                stats.adaptedsurfaces -= appliedsources;
                stats.failedsurfaces += appliedsources;
                stats.fallbacktriangles += appliedsources;
                stats.reasons[reason] += appliedsources;
                debugstate = DEBUG_FAILED;
                reportbatchfailure(*primary, originaltriangles, reason, true);
                return false;
            }

            generateframes(projectedvertices, projectedindices);
            int vertexbase = vertices.length();
            for(const ::vertex &vertex : projectedvertices) vertices.add(vertex);
            originalindices.move(indices);
            for(size_t i = 0; i < projectedindices.size(); ++i) indices.add(uint(vertexbase) + projectedindices[i]);
            for(size_t i = 0; i < fallbackindices.size(); ++i) indices.add(fallbackindices[i]);

            debugstate = failedsources ? DEBUG_PARTIAL : DEBUG_APPLIED;
            if(failedsources) stats.partialbatches++;
            regionindices += indices.length();
            stats.adaptivetriangles += int(projectedindices.size()/3);
            stats.generationmillis += max(getclockmillis() - start, 0);
            stats.memorybytes += projectedvertices.size()*sizeof(::vertex) + projectedindices.size()*sizeof(uint);
            float displacementa = geometry.minheight*amplitudescale + amplitudebias,
                  displacementb = geometry.maxheight*amplitudescale + amplitudebias;
            if(stats.adaptedsurfaces == appliedsources)
            {
                stats.mindisplacement = min(displacementa, displacementb);
                stats.maxdisplacement = max(displacementa, displacementb);
            }
            else
            {
                stats.mindisplacement = min(stats.mindisplacement, min(displacementa, displacementb));
                stats.maxdisplacement = max(stats.maxdisplacement, max(displacementa, displacementb));
            }
            return true;
        }

        void endworld(const vector<::vertex> &vertices, vtxarray *va)
        {
            if(va && vertices.length() > regionbasevertices) regioncaches[va].adaptivevertices = vertices.length() - regionbasevertices;
            if(adaptivemeshdebug >= 1 && worldstats.surfaces)
            {
                conoutf(CON_INFO, "adaptive world mesh: %d source batches, %d surfaces, %d heightmapped, %d applied, %d failed, %d ineligible, "
                        "%d partial batches", worldstats.sourcebatches, worldstats.surfaces, worldstats.heightmappedsurfaces,
                        worldstats.adaptedsurfaces, worldstats.failedsurfaces, worldstats.ineligiblesurfaces, worldstats.partialbatches);
                conoutf(CON_INFO, "adaptive world mesh: %d original triangles, %d generated triangles, %d fallback triangles, %d ms, "
                        "%.3f KiB GPU geometry",
                        worldstats.originaltriangles, worldstats.adaptivetriangles, worldstats.fallbacktriangles, worldstats.generationmillis,
                        worldstats.memorybytes/1024.0f);
                conoutf(CON_INFO, "adaptive world mesh: displacement bounds [%.8g, %.8g]", worldstats.mindisplacement,
                        worldstats.maxdisplacement);
                loopi(worldstatistics::REASON_COUNT) if(worldstats.reasons[i])
                    conoutf(CON_INFO, "adaptive world mesh: %d surface(s): %s", worldstats.reasons[i], reasonname(i));
                if(adaptivemeshdebug >= 2)
                    conoutf(CON_INFO, "adaptive seam mesh: %d shared edges, %d constrained edges, %d constrained vertices, %d transition triangles, "
                            "%d material boundaries, %d UV boundaries", worldstats.sharededges, worldstats.constrainededges,
                            worldstats.constrainedvertices, worldstats.transitiontriangles, worldstats.materialboundaries, worldstats.uvboundaries);
            }
            builddisplacementmargin = max(builddisplacementmargin, max(fabsf(worldstats.mindisplacement), fabsf(worldstats.maxdisplacement)));
            surfaces.clear();
            regionsources.clear();
            worldboundaries.clear();
            pruneacmcache();
        }

        void cacheelement(vtxarray *va, int index, const vector<uint> &adaptiveindices, const vector<uint> &originalindices, bool adaptive)
        {
            if(!va || index < 0) return;
            std::unordered_map<vtxarray *, regioncache>::iterator found = regioncaches.find(va);
            if(found == regioncaches.end()) return;
            regioncache &cache = found->second;
            if(cache.elements.size() <= size_t(index)) cache.elements.resize(index + 1);
            cachedelement &element = cache.elements[index];
            if(adaptive && adaptiveindices.length())
                element.adaptiveindices.assign(adaptiveindices.getbuf(), adaptiveindices.getbuf() + adaptiveindices.length());
            else element.adaptiveindices.clear();
            if(originalindices.length())
                element.originalindices.assign(originalindices.getbuf(), originalindices.getbuf() + originalindices.length());
            else element.originalindices.clear();
        }

        void finishworld(vtxarray *va, int indexcapacity)
        {
            if(!va) return;
            std::unordered_map<vtxarray *, regioncache>::iterator found = regioncaches.find(va);
            if(found == regioncaches.end()) return;
            found->second.indexcapacity = indexcapacity;
        }

        static void selectindices(vtxarray *va, regioncache &cache, bool active)
        {
            if(!va->edata || !va->ebuf || !va->texelems) return;
            uint *output = va->edata + va->eoffset;
            int offset = 0;
            for(size_t i = 0; i < cache.elements.size(); ++i)
            {
                const cachedelement &cached = cache.elements[i];
                const std::vector<uint> &indices = active && va->texelems[i].adaptive ? cached.adaptiveindices : cached.originalindices;
                va->texelems[i].minvert = UINT_MAX;
                va->texelems[i].maxvert = 0;
                for(size_t index = 0; index < indices.size(); ++index)
                {
                    uint vertex = indices[index] + va->voffset;
                    output[offset + index] = vertex;
                    va->texelems[i].minvert = min(va->texelems[i].minvert, vertex);
                    va->texelems[i].maxvert = max(va->texelems[i].maxvert, vertex);
                }
                va->texelems[i].length = uint(indices.size());
                offset += int(indices.size());
            }
            int element = 0;
            va->tris = 0;
            loopi(va->texs) va->tris += va->texelems[element++].length/3;
            va->blendtris = 0;
            loopi(va->blends) va->blendtris += va->texelems[element++].length/3;
            va->alphabacktris = 0;
            loopi(va->alphaback) va->alphabacktris += va->texelems[element++].length/3;
            va->alphafronttris = 0;
            loopi(va->alphafront) va->alphafronttris += va->texelems[element++].length/3;
            va->refracttris = 0;
            loopi(va->refract) va->refracttris += va->texelems[element++].length/3;
            va->alphatris = va->alphabacktris + va->alphafronttris + va->refracttris;

            gle::bindebo(va->ebuf);
            glBufferSubData_(GL_ELEMENT_ARRAY_BUFFER, va->eoffset*sizeof(uint), offset*sizeof(uint), output);
            gle::clearebo();
            cache.active = active;
        }

        static void reportdynamicstatistics()
        {
            if(adaptivemeshdebug < 1 || totalmillis - dynamicreportmillis < 250) return;
            int active = 0, vertices = 0, triangles = 0, batches = 0, fallback = 0,
                capacityrejections = worldstats.reasons[worldstatistics::REASON_VERTEX_LIMIT] +
                                     worldstats.reasons[worldstatistics::REASON_INDEX_LIMIT];
            size_t memory = 0;
            for(std::unordered_map<vtxarray *, regioncache>::const_iterator entry = regioncaches.begin(); entry != regioncaches.end(); ++entry)
            {
                const vtxarray *va = entry->first;
                const regioncache &cache = entry->second;
                memory += size_t(cache.adaptivevertices)*sizeof(::vertex) + cache.indexcapacity*sizeof(uint);
                if(cache.active)
                {
                    active++;
                    vertices += cache.adaptivevertices;
                    for(size_t i = 0; i < cache.elements.size(); ++i) if(va->texelems && va->texelems[i].adaptive)
                    {
                        triangles += int(cache.elements[i].adaptiveindices.size()/3);
                        batches++;
                    }
                }
                else for(size_t i = 0; i < cache.elements.size(); ++i) if(va->texelems && va->texelems[i].adaptive)
                    fallback += int(cache.elements[i].originalindices.size()/3);
            }
            uint hash = uint(active) ^ (uint(vertices)<<1) ^ (uint(triangles)<<3) ^ (uint(batches)<<5) ^ (uint(fallback)<<7) ^
                        (uint(capacityrejections)<<9);
            if(int(hash) != dynamicreporthash)
            {
                conoutf(CON_INFO, "adaptive regions: %d active, %d cached, %d active vertices, %d active triangles, %d rendering batches, "
                        "%.3f KiB cached GPU geometry, %d distance fallback surfaces, %d capacity rejections", active,
                        int(regioncaches.size()), vertices, triangles, batches, memory/1024.0f, fallback, capacityrejections);
                dynamicreporthash = int(hash);
            }
            dynamicreportmillis = totalmillis;
        }

        void update(vtxarray *va, const vec &position)
        {
            if(positionmillis != totalmillis)
            {
                positionmillis = totalmillis;
                float distance = max(adaptivemeshdistance, 0.0f), hysteresis = max(adaptivemeshhysteresis, 0.0f),
                      prefetch = max(adaptivemeshprefetchdistance, 0.0f);
                if(positionserial == 0 || position.squaredist(lastposition) > 0.0f || distance != lastactivationdistance ||
                   hysteresis != lastactivationhysteresis || prefetch != lastprefetchdistance)
                {
                    lastposition = position;
                    lastactivationdistance = distance;
                    lastactivationhysteresis = hysteresis;
                    lastprefetchdistance = prefetch;
                    ++positionserial;
                }
            }
            std::unordered_map<vtxarray *, regioncache>::iterator found = regioncaches.find(va);
            if(found == regioncaches.end() || found->second.positionserial == positionserial) return;
            regioncache &cache = found->second;
            cache.positionserial = positionserial;

            float maximum = max(adaptivemeshdistance, 0.0f);
            float regiondistance = position.dist_to_bb(va->geommin, va->geommax);
            float prefetch = max(adaptivemeshprefetchdistance, 0.0f), hysteresis = cache.active ? max(adaptivemeshhysteresis, 0.0f) : 0.0f;
            bool active = maximum > 0.0f && regiondistance <= maximum + prefetch + hysteresis;
            if(active != cache.active) selectindices(va, cache, active);
            reportdynamicstatistics();
        }

        void remove(vtxarray *va)
        {
            regioncaches.erase(va);
        }

        void renderdebug()
        {
            if(!::adaptivemesh || !adaptivemeshdebug) return;

            Shader *heightshader = adaptivemeshdebug >= 2 ? lookupshaderbyname("adaptivemeshheight") : NULL;
            if(adaptivemeshdebug >= 2 && (!heightshader || heightshader == nullshader)) return;
            Shader *outlineshader = !heightshader ? lookupshaderbyname("adaptivemeshoutline") : NULL;
            if(!heightshader && (!outlineshader || outlineshader == nullshader)) return;

            if(heightshader)
            {
                heightshader->set();
                gle::enabletexcoord0();
                glActiveTexture_(GL_TEXTURE0);
                enablepolygonoffset(GL_POLYGON_OFFSET_FILL);
            }
            else
            {
                outlineshader->set();
                gle::color(outlinecolour);
                glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
                enablepolygonoffset(GL_POLYGON_OFFSET_LINE);
                if(!dtoutline) glDisable(GL_DEPTH_TEST);
            }
            gle::enablevertex();
            gle::enabletexcoord1();
            glDepthMask(GL_FALSE);

            vtxarray *previous = NULL;
            for(vtxarray *va = visibleva; va; va = va->next)
            {
                if(va->occluded >= OCCLUDE_BB || !va->texelems) continue;
                int elements = va->texs + va->blends + va->alphaback + va->alphafront + va->refract;
                if(!elements) continue;
                if(!previous || va->vbuf != previous->vbuf || va->ebuf != previous->ebuf)
                {
                    gle::bindvbo(va->vbuf);
                    gle::bindebo(va->ebuf);
                    const ::vertex *pointer = NULL;
                    gle::vertexpointer(sizeof(::vertex), pointer->pos.v);
                    gle::texcoord1pointer(sizeof(::vertex), pointer->basepos.v, GL_FLOAT, 3);
                    if(heightshader) gle::texcoord0pointer(sizeof(::vertex), pointer->tc.v, GL_FLOAT, 3);
                }
                int offset = 0;
                for(int i = 0; i < elements;)
                {
                    const elementset &element = va->texelems[i];
                    if((heightshader && !element.adaptive) || !element.length)
                    {
                        offset += element.length;
                        ++i;
                        continue;
                    }

                    if(heightshader)
                    {
                        bool alphachannel = false;
                        Texture *texture = debugheighttexture(element, alphachannel);
                        if(!texture)
                        {
                            offset += element.length;
                            ++i;
                            continue;
                        }

                        int length = element.length;
                        uint minvert = element.minvert, maxvert = element.maxvert;
                        while(++i < elements && va->texelems[i].adaptive && va->texelems[i].length)
                        {
                            bool nextalpha = false;
                            Texture *nexttexture = debugheighttexture(va->texelems[i], nextalpha);
                            if(nexttexture != texture || nextalpha != alphachannel) break;
                            const elementset &next = va->texelems[i];
                            length += next.length;
                            minvert = min(minvert, next.minvert);
                            maxvert = max(maxvert, next.maxvert);
                        }
                        glBindTexture(GL_TEXTURE_2D, texture->id);
                        LOCALPARAMF(heightchannel, alphachannel ? 1.0f : 0.0f);
                        glDrawRangeElements_(GL_TRIANGLES, minvert, maxvert, length, GL_UNSIGNED_INT,
                                             (uint *)0 + va->eoffset + offset);
                        offset += length;
                        continue;
                    }

                    switch(element.adaptivestate)
                    {
                        case DEBUG_APPLIED: gle::colorub(64, 255, 64); break;
                        case DEBUG_PARTIAL: gle::colorub(255, 224, 32); break;
                        case DEBUG_FAILED: gle::colorub(255, 48, 48); break;
                        default: gle::colorub(144, 144, 144); break;
                    }
                    int length = element.length;
                    uint minvert = element.minvert, maxvert = element.maxvert;
                    while(++i < elements && va->texelems[i].adaptivestate == element.adaptivestate && va->texelems[i].length)
                    {
                        const elementset &next = va->texelems[i];
                        length += next.length;
                        minvert = min(minvert, next.minvert);
                        maxvert = max(maxvert, next.maxvert);
                    }
                    glDrawRangeElements_(GL_TRIANGLES, minvert, maxvert, length, GL_UNSIGNED_INT,
                                         (uint *)0 + va->eoffset + offset);
                    offset += length;
                }
                previous = va;
            }

            glDepthMask(GL_TRUE);
            if(heightshader)
            {
                disablepolygonoffset(GL_POLYGON_OFFSET_FILL);
                gle::disabletexcoord0();
            }
            else
            {
                if(!dtoutline) glEnable(GL_DEPTH_TEST);
                disablepolygonoffset(GL_POLYGON_OFFSET_LINE);
                glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
            }
            gle::clearvbo();
            gle::clearebo();
            gle::disablevertex();
            gle::disabletexcoord1();
        }

        float displacementmargin()
        {
            return ::adaptivemesh ? builddisplacementmargin : 0.0f;
        }

        const mesh &lastmesh() { return inspectedmesh; }
        const statistics &laststatistics() { return inspectedstats; }

        static void printallstatistics()
        {
            printstatistics(inspectedstats);
            reportacmstatistics();
        }

        void printstatistics(const statistics &stats)
        {
            conoutf(CON_INFO, "adaptive mesh: %dx%d, %d vertices, %d triangles, %d ms, %.3f KiB", stats.width, stats.height, stats.vertices,
                    stats.triangles, stats.generationmillis, stats.memorybytes/1024.0f);
            conoutf(CON_INFO, "adaptive mesh: error max %.8g, average %.8g; height bounds [%.8g, %.8g]; stopped by %s", stats.maxerror,
                    stats.averageerror, stats.minheight, stats.maxheight, stopname(stats.stoppedby));
            conoutf(CON_INFO, "adaptive mesh: displacement bounds [%.8g, %.8g]", stats.mindisplacement, stats.maxdisplacement);
            conoutf(CON_INFO, "adaptive mesh: repeat boundaries X=%s Y=%s", stats.seamlessx ? "compatible" : "non-seamless",
                    stats.seamlessy ? "compatible" : "non-seamless");
        }
    }
}

ICOMMAND(adaptivemeshinspect, "s", (char *filename), renderer::adaptivemesh::generatefile(filename));
ICOMMAND(adaptivemeshmaterial, "i", (int *vslot), renderer::adaptivemesh::generatematerial(*vslot));
ICOMMAND(adaptivemeshstats, "", (), renderer::adaptivemesh::printallstatistics());
ICOMMAND(adaptivemeshexport, "s", (char *filename), renderer::adaptivemesh::exportobj(filename));
