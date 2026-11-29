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
#include <map>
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
VARP(adaptivemeshwriteadm, 0, 0, 1);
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
                bool seamlessx, seamlessy;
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

            struct materialmesh
            {
                struct variant
                {
                    int budget;
                    mesh geometry;

                    variant(int budget) : budget(budget) {}
                };

                std::string source;
                mesh geometry;
                statistics stats;
                std::vector<float> heights;
                std::vector<variant> variants;
                int width, height;
                bool loaded, generated, valid;

                materialmesh() : width(0), height(0), loaded(false), generated(false), valid(false) {}
            };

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

            struct boundaryincident
            {
                const Slot *slot;
                vec2 uv[2];
                vec normal;
                float scale, bias;
                bool adaptive;

                boundaryincident() : slot(NULL), scale(0), bias(0), adaptive(false) {}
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

            struct basevertex
            {
                int index;
                vec base;

                basevertex(int index, const vec &base) : index(index), base(base) {}
            };

            struct batchrequest
            {
                VSlot *vslot, *layer;
                const vector<::vertex> *vertices;
                const vector<uint> *indices;
                int layermask, sourceindices, sourcevertices, debugstate;
                float coverage;
                uint64_t signature;
                bool adaptive, cachehit, complete, fromcache;
                std::vector<::vertex> generatedvertices;
                std::vector<vec> generatedbases;
                std::vector<uint> generatedindices;
                worldstatistics stats;
                bool boundsvalid;
                vec boundsmin, boundsmax;

                batchrequest(VSlot &vslot, VSlot *layer, int layermask, const vector<::vertex> &vertices, const vector<uint> &indices, float coverage,
                             bool adaptive, bool cachehit)
                    : vslot(&vslot), layer(layer), vertices(&vertices), indices(&indices), layermask(layermask), sourceindices(indices.length()),
                      sourcevertices(vertices.length()), debugstate(DEBUG_INELIGIBLE), coverage(coverage), signature(0), adaptive(adaptive),
                      cachehit(cachehit), complete(false), fromcache(false), boundsvalid(false)
                {}
            };

            struct cachedbatch
            {
                uint64_t signature;
                int sourceindices, sourcevertices, debugstate;
                bool adaptive, boundsvalid;
                std::vector<::vertex> vertices;
                std::vector<vec> bases;
                std::vector<uint> indices;
                worldstatistics stats;
                vec boundsmin, boundsmax;

                cachedbatch()
                    : signature(0), sourceindices(0), sourcevertices(0), debugstate(DEBUG_INELIGIBLE), adaptive(false), boundsvalid(false)
                {}
            };

            struct generationcontext
            {
                worldstatistics stats;
                std::vector<basevertex> basevertices;
                bool boundsvalid;
                vec boundsmin, boundsmax;

                generationcontext() : boundsvalid(false) {}
            };

            struct cachedelement
            {
                std::vector<uint> adaptiveindices, originalindices;
            };

            struct regioncache
            {
                std::vector<cachedelement> elements;
                int indexcapacity, activeindices, originalindices, adaptivevertices;
                int positionserial;
                bool active;

                regioncache() : indexcapacity(0), activeindices(0), originalindices(0), adaptivevertices(0), positionserial(-1), active(true) {}
            };

            static std::vector<materialmesh> materialmeshes;
            static std::unordered_map<vtxarray *, regioncache> regioncaches;
            static std::map<boundarykey, boundaryinfo> worldboundaries;
            static std::vector<batchrequest> worldbatches;
            static std::vector<basevertex> worldbasevertices;
            static int worldsourcevertices = 0;
            static worldstatistics worldstats;
            static bool worldboundsvalid = false;
            static vec worldboundsmin, worldboundsmax;
            static int dynamicreportmillis = 0, dynamicreporthash = -1;
            static int positionmillis = -1, positionserial = 0;
            static vec lastposition;
            static float lastactivationdistance = -1.0f, lastactivationhysteresis = -1.0f, lastprefetchdistance = -1.0f;
            static thread_local generationcontext *activegeneration = NULL;
            static SDL_mutex *bakemutex = NULL;
            static std::vector<int> bakequeue;
            static std::vector<int> hmmqueue;
            static volatile bool bakecanceled = false, checkbakeprogress = false;
            static int bakeprocessed = 0, baketotaljobs = 0, bakeprocessedsurfaces = 0, baketotalsurfaces = 0, bakevertices = 0,
                       baketriangles = 0, bakeworkers = 0, bakestartmillis = 0;
            static int hmmprocessed = 0, hmmtotal = 0;
            static std::vector<cachedbatch> loadedbatches, mapbatches;
            static size_t loadedbatchcursor = 0;
            static string pendingmapname = "";
            static bool mapcacheusable = false, mapbakecanceled = false, mapbakeactive = false, mapbakedeferred = false;
            static int mapbakestart = 0, mapworkerpeak = 0, maphmmmillis = 0, mapworldmillis = 0, mapseammillis = 0,
                       mapfinalizemillis = 0;

            static void bakeworld();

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
                const float z0 = field.at(p0)/area, z1 = field.at(p1)/area, z2 = field.at(p2)/area;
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
                            float error = fabsf(z0*w0 + z1*w1 + z2*w2 - field.at(x, y));
                            if(error > maxerror)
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

            static bool equaledges(const float *heights, int width, int height, bool horizontal)
            {
                const float tolerance = 1e-7f;
                if(horizontal)
                {
                    loopi(height) if(fabsf(heights[i*width] - heights[i*width + width - 1]) > tolerance) return false;
                }
                else loopi(width) if(fabsf(heights[i] - heights[(height - 1)*width + i]) > tolerance) return false;
                return true;
            }

            static int filtercoordinate(int value, int size, bool seamless)
            {
                if(!seamless) return clamp(value, 0, size - 1);
                int period = size - 1;
                value %= period;
                if(value < 0) value += period;
                return value;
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

                std::vector<float> temporary(field.values.size()), filtered(field.values.size());
                loop(y, field.height) loop(x, field.width)
                {
                    float value = 0;
                    for(int i = -radius; i <= radius; ++i)
                        value += field.at(filtercoordinate(x + i, field.width, field.seamlessx), y)*weights[i + radius];
                    temporary[y*field.width + x] = value;
                }
                if(field.seamlessx) loop(y, field.height) temporary[y*field.width + field.width - 1] = temporary[y*field.width];

                loop(y, field.height) loop(x, field.width)
                {
                    float value = 0;
                    for(int i = -radius; i <= radius; ++i)
                    {
                        int sourcey = filtercoordinate(y + i, field.height, field.seamlessy);
                        value += temporary[sourcey*field.width + x]*weights[i + radius];
                    }
                    filtered[y*field.width + x] = value;
                }
                if(field.seamlessy) loop(x, field.width) filtered[(field.height - 1)*field.width + x] = filtered[x];
                field.values.swap(filtered);
            }

            class triangulator
            {
                const heightfield &field;
                std::vector<point> points, candidates;
                std::vector<int> triangles, halfedges, queueindexes, queue, pending;
                std::vector<float> errors;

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

                bool haspoint(const point &p) const { return std::find(points.begin(), points.end(), p) != points.end(); }

                int insertioncost(const point &p) const
                {
                    return p.x == 0 || p.x == field.width - 1 || p.y == 0 || p.y == field.height - 1 ? 1 : 2;
                }

                void pairedpoints(const point &p, std::vector<point> &result) const
                {
                    result.push_back(p);
                    if(field.seamlessx && (p.x == 0 || p.x == field.width - 1))
                        result.push_back(point(p.x ? 0 : field.width - 1, p.y));
                    if(field.seamlessy && (p.y == 0 || p.y == field.height - 1))
                        result.push_back(point(p.x, p.y ? 0 : field.height - 1));
                    for(size_t i = 0; i < result.size(); ++i)
                        for(size_t j = i + 1; j < result.size();) if(result[i] == result[j]) result.erase(result.begin() + j); else ++j;
                }

            public:
                triangulator(const heightfield &field) : field(field) {}

                stopreason run(float maxerror, int maxtriangles)
                {
                    int p0 = addpoint(point(0, 0)), p1 = addpoint(point(field.width - 1, 0));
                    int p2 = addpoint(point(0, field.height - 1)), p3 = addpoint(point(field.width - 1, field.height - 1));
                    int t0 = addtriangle(p3, p0, p2, -1, -1, -1);
                    addtriangle(p0, p3, p1, t0, -1, -1);
                    flush();

                    for(;;)
                    {
                        float error = errors[queue[0]];
                        if(error <= maxerror) return error == 0 ? STOP_EXACT : STOP_ERROR;
                        std::vector<point> insertions;
                        pairedpoints(candidates[queue[0]], insertions);
                        int cost = 0;
                        for(size_t i = 0; i < insertions.size(); ++i) if(!haspoint(insertions[i])) cost += insertioncost(insertions[i]);
                        if(int(queue.size()) + cost > maxtriangles) return STOP_TRIANGLE_BUDGET;
                        for(size_t i = 0; i < insertions.size(); ++i)
                        {
                            if(haspoint(insertions[i])) continue;
                            int triangle = findtriangle(insertions[i]);
                            if(triangle < 0) return STOP_INVALID_INPUT;
                            split(triangle, insertions[i]);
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
                if(adaptivemeshdebug < 1 || activegeneration) return;
                loopi(surfaces)
                    conoutf(attempted ? CON_WARN : CON_INFO, "adaptive surface: vslot %d slot %d triangle %d %s: %s",
                            vslot.index, vslot.slot ? vslot.slot->index : -1, i, attempted ? "failed" : "skipped", reasonname(reason));
            }

            static bool supportedmaterial(const VSlot &vslot, int *reason = NULL)
            {
                int result = worldstatistics::REASON_NONE;
                if(!::adaptivemesh || mapbakedeferred) result = worldstatistics::REASON_DISABLED;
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

            static materialmesh *findmaterialmesh(const std::string &source)
            {
                for(size_t i = 0; i < materialmeshes.size(); ++i) if(materialmeshes[i].source == source) return &materialmeshes[i];
                return NULL;
            }

            static materialmesh &preparematerialmesh(const VSlot &vslot)
            {
                Slot &slot = *vslot.slot;
                int depthindex = depthtexture(slot);
                std::string filename = depthindex >= 0 ? materialfilename(slot, slot.sts[depthindex]) : std::string();
                materialmesh *cached = findmaterialmesh(filename);
                if(cached) return *cached;
                if(!cached)
                {
                    materialmeshes.push_back(materialmesh());
                    cached = &materialmeshes.back();
                }
                materialmesh &entry = *cached;
                entry.source = filename;
                entry.geometry.clear();
                entry.stats = statistics();
                entry.heights.clear();
                entry.variants.clear();
                entry.width = entry.height = 0;
                entry.loaded = false;
                entry.generated = false;
                entry.valid = false;
                if(depthindex < 0) return entry;
                ImageData image;
                if(!loadtexturedata(filename.c_str(), image, false) || !image.data || image.compressed) return entry;
                entry.width = image.w;
                entry.height = image.h;
                entry.heights.resize(size_t(image.w)*image.h);
                int pitch = image.pitch > 0 ? image.pitch : image.w*image.bpp;
                loop(y, image.h)
                {
                    const uchar *source = image.data + y*pitch;
                    loop(x, image.w) entry.heights[y*image.w + x] = source[x*image.bpp]/255.0f;
                }
                entry.loaded = true;
                return entry;
            }

            static bool generatematerialmesh(materialmesh &entry)
            {
                if(entry.generated) return entry.valid;
                if(!entry.loaded || entry.heights.empty()) return false;
                entry.generated = true;
                entry.valid = generate(entry.heights.data(), entry.width, entry.height, currentoptions(), entry.geometry, &entry.stats);
                return entry.valid;
            }

            static materialmesh &loadmaterialmesh(const VSlot &vslot)
            {
                materialmesh &entry = preparematerialmesh(vslot);
                generatematerialmesh(entry);
                return entry;
            }

            static const VSlot *projectionvslot(const VSlot &vslot, const VSlot *other, int layermask, int *reason = NULL, bool *cachehit = NULL,
                                                bool geometryrequired = true)
            {
                const VSlot *base, *layer;
                materiallayers(vslot, other, layermask, base, layer);
                int basereason = worldstatistics::REASON_NONE, layerreason = worldstatistics::REASON_NONE;
                if(supportedmaterial(*base, &basereason))
                {
                    std::string source = materialfilename(*base->slot, base->slot->sts[depthtexture(*base->slot)]);
                    materialmesh *cached = findmaterialmesh(source);
                    bool hit = cached != NULL;
                    materialmesh &material = geometryrequired ? loadmaterialmesh(*base) : preparematerialmesh(*base);
                    if((geometryrequired ? material.valid && !material.geometry.indices.empty() : material.loaded))
                    {
                        if(cachehit) *cachehit = hit;
                        return base;
                    }
                    basereason = worldstatistics::REASON_HEIGHTMAP_LOAD;
                }
                if(layer && supportedmaterial(*layer, &layerreason))
                {
                    std::string source = materialfilename(*layer->slot, layer->slot->sts[depthtexture(*layer->slot)]);
                    materialmesh *cached = findmaterialmesh(source);
                    bool hit = cached != NULL;
                    materialmesh &material = geometryrequired ? loadmaterialmesh(*layer) : preparematerialmesh(*layer);
                    if((geometryrequired ? material.valid && !material.geometry.indices.empty() : material.loaded))
                    {
                        if(cachehit) *cachehit = hit;
                        return layer;
                    }
                    layerreason = worldstatistics::REASON_HEIGHTMAP_LOAD;
                }
                if(reason)
                    *reason = layer && basereason == worldstatistics::REASON_NO_HEIGHTMAP ? layerreason : basereason;
                return NULL;
            }

            static const mesh &budgetmesh(materialmesh &material, int trianglebudget)
            {
                trianglebudget = clamp(trianglebudget, 2, adaptivemeshmaxtris);
                if(int(material.geometry.indices.size()/3) <= trianglebudget || material.heights.empty()) return material.geometry;
                int bucket = 2;
                while(bucket <= trianglebudget/2 && bucket <= adaptivemeshmaxtris/2) bucket *= 2;
                for(size_t i = 0; i < material.variants.size(); ++i)
                    if(material.variants[i].budget == bucket) return material.variants[i].geometry;
                material.variants.push_back(materialmesh::variant(bucket));
                materialmesh::variant &variant = material.variants.back();
                options settings = currentoptions();
                settings.maxtriangles = bucket;
                statistics stats;
                if(!generate(material.heights.data(), material.width, material.height, settings, variant.geometry, &stats))
                    return material.geometry;
                return variant.geometry;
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

            static void clipedge(std::vector<clipvertex> &polygon, const vec2 &a, const vec2 &b, float winding)
            {
                if(polygon.empty()) return;
                std::vector<clipvertex> output;
                output.reserve(polygon.size() + 1);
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
                return std::isfinite(scale) && std::isfinite(bias);
            }

            static vec2 materialuv(const VSlot &vslot, const vec &position, int dimension)
            {
                Texture *texture = vslot.slot && !vslot.slot->sts.empty() ? vslot.slot->sts[0].t : notexture;
                const texrotation &rotation = texrotations[vslot.rotation];
                float factor = TEX_SCALE/vslot.scale,
                      width = rotation.flipx ? -texture->xs : texture->xs,
                      height = rotation.flipy ? -texture->ys : texture->ys,
                      scalex = factor/width, scaley = factor/height,
                      offsetx = -(rotation.swapxy ? vslot.offset.y : vslot.offset.x)/width,
                      offsety = -(rotation.swapxy ? vslot.offset.x : vslot.offset.y)/height;
                static const int sdimensions[] = { 1, 0, 0 }, tdimensions[] = { 2, 2, 1 };
                int sdimension = sdimensions[dimension], tdimension = tdimensions[dimension];
                if(rotation.swapxy)
                    return vec2(position[tdimension]*(dimension <= 1 ? -scalex : scalex) + offsetx,
                                position[sdimension]*scaley + offsety);
                return vec2(position[sdimension]*scalex + offsetx,
                            position[tdimension]*(dimension <= 1 ? -scaley : scaley) + offsety);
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

            static bool repeatboundary(const vec2 &uv, const mesh &geometry)
            {
                const float tolerance = 1e-5f;
                return (!geometry.seamlessx && fabsf(uv.x - floorf(uv.x + 0.5f)) <= tolerance) ||
                       (!geometry.seamlessy && fabsf(uv.y - floorf(uv.y + 0.5f)) <= tolerance);
            }

            static bool generatefile(const char *filename)
            {
                ImageData image;
                if(!loadtexturedata(filename, image, true) || !image.data || image.compressed)
                {
                    conoutf(CON_ERROR, "adaptive mesh: unable to read heightmap %s", filename);
                    return false;
                }
                if(!generate(image, currentoptions(), inspectedmesh, &inspectedstats)) return false;
                if(adaptivemeshdebug < 1) printstatistics(inspectedstats);
                return true;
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
                Slot &slot = *vslot.slot;
                int depthindex = -1;
                loopv(slot.sts) if(slot.sts[i].type == TEX_DEPTH) { depthindex = i; break; }
                if(depthindex < 0)
                {
                    conoutf(CON_ERROR, "adaptive mesh: vslot %d has no displacement heightmap", vslotindex);
                    return false;
                }
                std::string filename = materialfilename(slot, slot.sts[depthindex]);
                return generatefile(filename.c_str());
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
            if(!std::isfinite(minheight) || !std::isfinite(maxheight) || !std::isfinite(mindisplacement) ||
               !std::isfinite(maxdisplacement) || !std::isfinite(maxerror) || !std::isfinite(averageerror)) return false;
            for(size_t i = 0; i < vertices.size(); ++i)
            {
                const vertex &v = vertices[i];
                if(!std::isfinite(v.position.x) || !std::isfinite(v.position.y) || !std::isfinite(v.position.z) ||
                   !std::isfinite(v.normal.x) || !std::isfinite(v.normal.y) || !std::isfinite(v.normal.z) ||
                   !std::isfinite(v.texcoord.x) || !std::isfinite(v.texcoord.y) || !std::isfinite(v.height) || !std::isfinite(v.error) ||
                   v.texcoord.x < 0 || v.texcoord.x > 1 || v.texcoord.y < 0 || v.texcoord.y > 1 || v.error < 0) return false;
            }
            for(size_t i = 0; i < triangleerrors.size(); ++i) if(!std::isfinite(triangleerrors[i]) || triangleerrors[i] < 0) return false;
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
            int start = getclockmillis();
            output.clear();
            statistics result;
            result.width = width;
            result.height = height;
            if(!heights || width < 2 || height < 2 || settings.maxtriangles < 2 || settings.maxerror < 0 || settings.filter < 0 ||
               !std::isfinite(settings.maxerror) || !std::isfinite(settings.filter) || !std::isfinite(settings.displacementscale))
            {
                if(stats) *stats = result;
                return false;
            }

            heightfield field;
            field.width = width;
            field.height = height;
            field.values.assign(heights, heights + size_t(width)*height);
            for(size_t i = 0; i < field.values.size(); ++i) if(!std::isfinite(field.values[i]))
            {
                if(stats) *stats = result;
                return false;
            }
            field.seamlessx = equaledges(heights, width, height, true);
            field.seamlessy = equaledges(heights, width, height, false);
            filterheightfield(field, settings.filter);

            triangulator builder(field);
            result.stoppedby = builder.run(settings.maxerror, settings.maxtriangles);
            const std::vector<point> &points = builder.getpoints();
            output.width = width;
            output.height = height;
            output.seamlessx = field.seamlessx;
            output.seamlessy = field.seamlessy;
            output.minheight = output.maxheight = field.values[0];
            output.mindisplacement = output.maxdisplacement = field.values[0]*settings.displacementscale;
            float extent = float(max(width - 1, height - 1));
            output.vertices.reserve(points.size());
            for(size_t i = 0; i < points.size(); ++i)
            {
                const point &p = points[i];
                vertex v;
                v.height = field.at(p);
                v.texcoord = vec2(float(p.x)/(width - 1), float(p.y)/(height - 1));
                v.position = vec(float(p.x)/extent, float(height - 1 - p.y)/extent, v.height*settings.displacementscale);
                output.minheight = min(output.minheight, v.height);
                output.maxheight = max(output.maxheight, v.height);
                output.mindisplacement = min(output.mindisplacement, v.position.z);
                output.maxdisplacement = max(output.maxdisplacement, v.position.z);
                output.vertices.push_back(v);
            }
            builder.gettriangles(output.indices);
            evaluatemesh(field, output);
            generatenormals(output);

            result.generationmillis = max(getclockmillis() - start, 0);
            result.vertices = int(output.vertices.size());
            result.triangles = int(output.indices.size()/3);
            result.memorybytes = output.memoryusage();
            result.maxerror = output.maxerror;
            result.averageerror = output.averageerror;
            result.minheight = output.minheight;
            result.maxheight = output.maxheight;
            result.mindisplacement = output.mindisplacement;
            result.maxdisplacement = output.maxdisplacement;
            result.seamlessx = output.seamlessx;
            result.seamlessy = output.seamlessy;
            bool valid = result.stoppedby != STOP_INVALID_INPUT && output.valid();
            if(!valid) result.stoppedby = STOP_INVALID_INPUT;
            if(stats) *stats = result;
            if(adaptivemeshdebug >= 1 && !activegeneration) printstatistics(result);
            if(adaptivemeshdebug >= 2 && !activegeneration)
                conoutf(valid ? CON_INFO : CON_ERROR, "adaptive mesh validation: %s, X boundary %s, Y boundary %s", valid ? "passed" : "failed",
                        output.seamlessx ? "repeat-compatible" : "source is non-seamless",
                        output.seamlessy ? "repeat-compatible" : "source is non-seamless");
            return valid;
        }

        bool generate(const ImageData &image, const options &settings, mesh &output, statistics *stats)
        {
            if(!image.data || image.compressed || image.w < 2 || image.h < 2 || image.bpp < 1)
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
            materialmeshes.clear();
            regioncaches.clear();
        }

        bool conforming()
        {
            return ::adaptivemesh != 0 && !mapbakedeferred;
        }

        namespace
        {
            static uint64_t hashbytes(uint64_t hash, const void *data, size_t length)
            {
                const uchar *bytes = (const uchar *)data;
                for(size_t i = 0; i < length; ++i) hash = (hash ^ bytes[i])*1099511628211ULL;
                return hash;
            }

            template<class T>
            static uint64_t hashvalue(uint64_t hash, const T &value)
            {
                return hashbytes(hash, &value, sizeof(value));
            }

            static uint64_t batchsignature(const VSlot &vslot, const VSlot *layer, int layermask, const vector<::vertex> &vertices,
                                           const vector<uint> &indices, const VSlot *primary)
            {
                uint64_t hash = 1469598103934665603ULL;
                hash = hashvalue(hash, layermask);
                hash = hashvalue(hash, vslot.index);
                int layerindex = layer ? layer->index : -1, primaryindex = primary ? primary->index : -1;
                hash = hashvalue(hash, layerindex);
                hash = hashvalue(hash, primaryindex);
                hash = hashvalue(hash, vslot.scale);
                hash = hashvalue(hash, vslot.rotation);
                hash = hashvalue(hash, vslot.offset.x);
                hash = hashvalue(hash, vslot.offset.y);
                if(layer)
                {
                    hash = hashvalue(hash, layer->scale);
                    hash = hashvalue(hash, layer->rotation);
                    hash = hashvalue(hash, layer->offset.x);
                    hash = hashvalue(hash, layer->offset.y);
                }
                hash = hashvalue(hash, adaptivemesherror);
                hash = hashvalue(hash, adaptivemeshfilter);
                hash = hashvalue(hash, adaptivemeshmaxtris);
                loopv(indices)
                {
                    uint index = indices[i];
                    hash = hashvalue(hash, index);
                    if(!vertices.inrange(size_t(index))) continue;
                    const ::vertex &vertex = vertices[index];
                    hash = hashbytes(hash, vertex.pos.v, sizeof(vertex.pos.v));
                    hash = hashbytes(hash, &vertex.norm, sizeof(vertex.norm));
                    hash = hashbytes(hash, vertex.tc.v, sizeof(vertex.tc.v));
                    hash = hashbytes(hash, &vertex.tangent, sizeof(vertex.tangent));
                }
                if(primary && primary->slot)
                {
                    Texture *diffuse = diffusetexture(*primary->slot);
                    if(diffuse)
                    {
                        hash = hashvalue(hash, diffuse->xs);
                        hash = hashvalue(hash, diffuse->ys);
                    }
                    int depthindex = depthtexture(*primary->slot);
                    if(depthindex >= 0)
                    {
                        std::string source = materialfilename(*primary->slot, primary->slot->sts[depthindex]);
                        hash = hashbytes(hash, source.data(), source.size());
                        materialmesh *material = findmaterialmesh(source);
                        if(material && !material->heights.empty())
                            hash = hashbytes(hash, material->heights.data(), material->heights.size()*sizeof(float));
                    }
                    float scale = 0, bias = 0;
                    if(displacementparams(*primary, scale, bias))
                    {
                        hash = hashvalue(hash, scale);
                        hash = hashvalue(hash, bias);
                    }
                }
                return hash;
            }

            static void loadcachedbatch(batchrequest &request, const cachedbatch &cached)
            {
                request.debugstate = cached.debugstate;
                request.adaptive = cached.adaptive;
                request.generatedvertices = cached.vertices;
                request.generatedbases = cached.bases;
                request.generatedindices = cached.indices;
                request.stats = cached.stats;
                request.boundsvalid = cached.boundsvalid;
                request.boundsmin = cached.boundsmin;
                request.boundsmax = cached.boundsmax;
                request.complete = request.fromcache = true;
            }

            static cachedbatch storecachedbatch(const batchrequest &request)
            {
                cachedbatch cached;
                cached.signature = request.signature;
                cached.sourceindices = request.sourceindices;
                cached.sourcevertices = request.sourcevertices;
                cached.debugstate = request.debugstate;
                cached.adaptive = request.adaptive;
                cached.boundsvalid = request.boundsvalid;
                cached.vertices = request.generatedvertices;
                cached.bases = request.generatedbases;
                cached.indices = request.generatedindices;
                cached.stats = request.stats;
                cached.boundsmin = request.boundsmin;
                cached.boundsmax = request.boundsmax;
                return cached;
            }

            template<class T>
            static bool readlittle(stream *file, T &value)
            {
                if(file->read(&value, sizeof(value)) != sizeof(value)) return false;
                value = lilswap(value);
                return true;
            }

            static void writevec(stream *file, const vec &value)
            {
                file->putlil<float>(value.x);
                file->putlil<float>(value.y);
                file->putlil<float>(value.z);
            }

            static bool readvec(stream *file, vec &value)
            {
                return readlittle(file, value.x) && readlittle(file, value.y) && readlittle(file, value.z);
            }

            static void writestatistics(stream *file, const worldstatistics &stats)
            {
                const int values[] =
                {
                    stats.surfaces, stats.adaptedsurfaces, stats.partialbatches, stats.failedsurfaces, stats.ineligiblesurfaces,
                    stats.heightmappedsurfaces, stats.sourcebatches, stats.originaltriangles, stats.adaptivetriangles, stats.fallbacktriangles,
                    stats.generationmillis, stats.sharededges, stats.constrainededges, stats.constrainedvertices, stats.materialboundaries,
                    stats.uvboundaries, stats.transitiontriangles
                };
                loopi(int(sizeof(values)/sizeof(values[0]))) file->putlil<int>(values[i]);
                loopi(worldstatistics::REASON_COUNT) file->putlil<int>(stats.reasons[i]);
                file->putlil<ullong>(ullong(stats.memorybytes));
                file->putlil<float>(stats.mindisplacement);
                file->putlil<float>(stats.maxdisplacement);
            }

            static bool readstatistics(stream *file, worldstatistics &stats)
            {
                int *values[] =
                {
                    &stats.surfaces, &stats.adaptedsurfaces, &stats.partialbatches, &stats.failedsurfaces, &stats.ineligiblesurfaces,
                    &stats.heightmappedsurfaces, &stats.sourcebatches, &stats.originaltriangles, &stats.adaptivetriangles,
                    &stats.fallbacktriangles, &stats.generationmillis, &stats.sharededges, &stats.constrainededges, &stats.constrainedvertices,
                    &stats.materialboundaries, &stats.uvboundaries, &stats.transitiontriangles
                };
                loopi(int(sizeof(values)/sizeof(values[0]))) if(!readlittle(file, *values[i])) return false;
                loopi(worldstatistics::REASON_COUNT) if(!readlittle(file, stats.reasons[i])) return false;
                ullong memorybytes = 0;
                if(!readlittle(file, memorybytes) || !readlittle(file, stats.mindisplacement) || !readlittle(file, stats.maxdisplacement))
                    return false;
                stats.memorybytes = size_t(memorybytes);
                return true;
            }

            static void writecachedbatch(stream *file, const cachedbatch &batch)
            {
                file->putlil<ullong>(ullong(batch.signature));
                file->putlil<int>(batch.sourceindices);
                file->putlil<int>(batch.sourcevertices);
                file->putlil<int>(batch.debugstate);
                file->putchar(batch.adaptive ? 1 : 0);
                file->putchar(batch.boundsvalid ? 1 : 0);
                file->putlil<uint>(uint(batch.vertices.size()));
                file->putlil<uint>(uint(batch.indices.size()));
                writestatistics(file, batch.stats);
                writevec(file, batch.boundsmin);
                writevec(file, batch.boundsmax);
                for(size_t i = 0; i < batch.vertices.size(); ++i)
                {
                    const ::vertex &vertex = batch.vertices[i];
                    writevec(file, vertex.pos);
                    file->write(&vertex.norm, sizeof(vertex.norm));
                    writevec(file, vertex.tc);
                    file->write(&vertex.tangent, sizeof(vertex.tangent));
                    writevec(file, batch.bases[i]);
                }
                for(size_t i = 0; i < batch.indices.size(); ++i) file->putlil<uint>(batch.indices[i]);
            }

            static bool validbatchgeometry(int sourceindices, int sourcevertices, int debugstate, const std::vector<::vertex> &vertices,
                                           const std::vector<vec> &bases, const std::vector<uint> &indices)
            {
                if(sourceindices < 0 || sourcevertices < 0 || indices.size()%3 || vertices.size() != bases.size() ||
                   debugstate < DEBUG_INELIGIBLE || debugstate > DEBUG_FAILED)
                    return false;
                for(size_t i = 0; i < vertices.size(); ++i)
                {
                    const ::vertex &vertex = vertices[i];
                    const vec &base = bases[i];
                    loopk(3) if(!std::isfinite(vertex.pos[k]) || !std::isfinite(vertex.tc[k]) || !std::isfinite(base[k])) return false;
                }
                for(size_t i = 0; i < indices.size(); ++i)
                {
                    uint index = indices[i];
                    if(index&0x80000000U)
                    {
                        if((index&0x7FFFFFFFU) >= vertices.size()) return false;
                    }
                    else if(index >= uint(sourcevertices)) return false;
                }
                return true;
            }

            static bool validcachedbatch(const cachedbatch &batch)
            {
                if(!validbatchgeometry(batch.sourceindices, batch.sourcevertices, batch.debugstate, batch.vertices, batch.bases, batch.indices) ||
                   !std::isfinite(batch.stats.mindisplacement) || !std::isfinite(batch.stats.maxdisplacement)) return false;
                if(batch.boundsvalid) loopk(3)
                    if(!std::isfinite(batch.boundsmin[k]) || !std::isfinite(batch.boundsmax[k]) || batch.boundsmin[k] > batch.boundsmax[k])
                        return false;
                return true;
            }

            static bool readcachedbatch(stream *file, cachedbatch &batch)
            {
                uint numvertices = 0, numindices = 0;
                int adaptive = file->getchar(), boundsvalid = file->getchar();
                if(adaptive < 0 || boundsvalid < 0) return false;
                batch.adaptive = adaptive != 0;
                batch.boundsvalid = boundsvalid != 0;
                if(!readlittle(file, numvertices) || !readlittle(file, numindices) || numvertices > 1U<<24 || numindices > 1U<<27 ||
                   numindices%3 || !readstatistics(file, batch.stats) || !readvec(file, batch.boundsmin) || !readvec(file, batch.boundsmax))
                    return false;
                batch.vertices.resize(numvertices);
                batch.bases.resize(numvertices);
                batch.indices.resize(numindices);
                for(uint i = 0; i < numvertices; ++i)
                {
                    ::vertex &vertex = batch.vertices[i];
                    if(!readvec(file, vertex.pos) || file->read(&vertex.norm, sizeof(vertex.norm)) != sizeof(vertex.norm) ||
                       !readvec(file, vertex.tc) || file->read(&vertex.tangent, sizeof(vertex.tangent)) != sizeof(vertex.tangent) ||
                       !readvec(file, batch.bases[i])) return false;
                    vertex.basepos = batch.bases[i];
                }
                for(uint i = 0; i < numindices; ++i) if(!readlittle(file, batch.indices[i])) return false;
                return validcachedbatch(batch);
            }

            static bool getadmfilename(const char *map, char *filename)
            {
                if((!map || !*map) && pendingmapname[0]) map = pendingmapname;
                if(!map || !*map) map = game::getclientmap();
                if(!map || !*map) return false;
                string pakname, mapname, cfgname;
                getmapfilenames(map, NULL, pakname, mapname, cfgname);
                nformatstring(filename, MAXSTRLEN, "sauerract/maps/%s.adm", mapname);
                path(filename);
                return true;
            }

            static bool loadadm(const char *map)
            {
                string filename;
                if(!getadmfilename(map, filename)) return false;
                stream *file = opengzfile(filename, "rb");
                if(!file) return false;
                char magic[4];
                ushort version = 0;
                int savedworld = 0, savedmaxtris = 0;
                float savederror = 0, savedfilter = 0;
                uint count = 0;
                bool valid = file->read(magic, sizeof(magic)) == sizeof(magic) && !memcmp(magic, "OADM", 4) && readlittle(file, version) &&
                             readlittle(file, savedworld) && readlittle(file, savederror) && readlittle(file, savedfilter) &&
                             readlittle(file, savedmaxtris) && readlittle(file, count) && version == 1 && savedworld == worldsize &&
                             savederror == adaptivemesherror && savedfilter == adaptivemeshfilter && savedmaxtris == adaptivemeshmaxtris &&
                             count <= 1U<<20;
                loadedbatches.clear();
                if(valid)
                {
                    loadedbatches.resize(count);
                    for(uint i = 0; i < count; ++i)
                    {
                        cachedbatch &batch = loadedbatches[i];
                        ullong signature = 0;
                        valid = readlittle(file, signature) && readlittle(file, batch.sourceindices) &&
                                readlittle(file, batch.sourcevertices) && readlittle(file, batch.debugstate) &&
                                batch.sourceindices >= 0 && batch.sourcevertices >= 0 && readcachedbatch(file, batch);
                        batch.signature = uint64_t(signature);
                        if(!valid) break;
                    }
                }
                delete file;
                if(!valid)
                {
                    loadedbatches.clear();
                    conoutf(CON_WARN, "adaptive mesh: ignored invalid cache %s", filename);
                    return false;
                }
                conoutf(CON_INFO, "adaptive mesh: loaded %d cached batches from %s", int(loadedbatches.size()), filename);
                return true;
            }

            static stream::offset saveadm(const char *map)
            {
                string filename;
                if(!getadmfilename(map, filename)) return -1;
                defformatstring(tempname, "%s.tmp", filename);
                for(size_t i = 0; i < mapbatches.size(); ++i) if(!validcachedbatch(mapbatches[i]))
                {
                    conoutf(CON_ERROR, "adaptive mesh: refusing to serialize invalid batch %d", int(i));
                    return -1;
                }
                stream *file = opengzfile(tempname, "wb");
                if(!file)
                {
                    conoutf(CON_ERROR, "adaptive mesh: unable to open temporary ADM %s for writing", tempname);
                    return -1;
                }
                file->write("OADM", 4);
                file->putlil<ushort>(1);
                file->putlil<int>(worldsize);
                file->putlil<float>(adaptivemesherror);
                file->putlil<float>(adaptivemeshfilter);
                file->putlil<int>(adaptivemeshmaxtris);
                file->putlil<uint>(uint(mapbatches.size()));
                for(size_t i = 0; i < mapbatches.size(); ++i) writecachedbatch(file, mapbatches[i]);
                bool written = file->flush();
                delete file;
                string source, destination;
                copystring(source, findfile(tempname, "wb"));
                copystring(destination, findfile(filename, "wb"));
                bool replaced = false;
                if(written)
                {
#ifdef WIN32
                    replaced = MoveFileExA(source, destination, MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH) != 0;
#else
                    replaced = rename(source, destination) == 0;
#endif
                }
                if(!replaced)
                {
                    ::remove(source);
                    conoutf(CON_ERROR, "adaptive mesh: unable to save %s; original retained", filename);
                    return -1;
                }
                stream *saved = openrawfile(filename, "rb");
                stream::offset size = saved ? saved->size() : stream::offset(-1);
                delete saved;
                if(size >= 0) conoutf(CON_INFO, "adaptive mesh: saved %s", filename);
                else conoutf(CON_ERROR, "adaptive mesh: saved ADM could not be reopened: %s", filename);
                return size;
            }
        }

        void setmapname(const char *map)
        {
            copystring(pendingmapname, map ? map : "");
        }

        void defermapbake(bool defer)
        {
            mapbakedeferred = defer;
        }

        void beginmapbake(const char *map)
        {
            materialmeshes.clear();
            mapbatches.clear();
            loadedbatchcursor = 0;
            mapbakecanceled = false;
            mapworkerpeak = maphmmmillis = mapworldmillis = mapseammillis = mapfinalizemillis = 0;
            mapbakestart = getclockmillis();
            string filename;
            mapbakeactive = ::adaptivemesh && !mapbakedeferred && getadmfilename(map, filename);
            mapcacheusable = mapbakeactive && loadadm(map);
        }

        void endmapbake(const char *map)
        {
            if(!mapbakeactive) return;
            int serializestart = getclockmillis();
            stream::offset filesize = -1;
            bool completecache = mapcacheusable && loadedbatchcursor == loadedbatches.size() && mapbatches.size() == loadedbatches.size();
            bool writesidecar = adaptivemeshwriteadm != 0;
            if(!mapbakecanceled && !completecache && writesidecar) filesize = saveadm(map);
            else if(completecache)
            {
                string filename;
                if(getadmfilename(map, filename))
                {
                    stream *file = openrawfile(filename, "rb");
                    filesize = file ? file->size() : stream::offset(-1);
                    delete file;
                }
            }
            int serializationmillis = max(getclockmillis() - serializestart, 0), totalmillis = max(getclockmillis() - mapbakestart, 0);
            size_t vertices = 0, triangles = 0;
            for(size_t i = 0; i < mapbatches.size(); ++i)
            {
                vertices += mapbatches[i].vertices.size();
                triangles += mapbatches[i].stats.adaptivetriangles;
            }
            if(mapbakecanceled) conoutf(CON_WARN, "adaptive mesh: map bake cancelled; existing ADM retained");
            else if(completecache)
            {
                if(filesize >= 0)
                    conoutf(CON_INFO, "adaptive mesh cache: reused %d vertices and %d triangles from ADM %.3f MiB", int(vertices), int(triangles),
                            filesize/(1024.0f*1024.0f));
                else conoutf(CON_ERROR, "adaptive mesh: loaded ADM could not be reopened for its file size");
            }
            else
            {
                conoutf(CON_INFO, "adaptive mesh bake: %d workers, HMM %d ms, world %d ms, seams %d ms, finalization %d ms, "
                        "serialization %d ms, total %d ms", mapworkerpeak, maphmmmillis, mapworldmillis, mapseammillis,
                        mapfinalizemillis, serializationmillis, totalmillis);
                if(!writesidecar)
                    conoutf(CON_INFO, "adaptive mesh bake: %d vertices, %d triangles (ADM writing disabled)", int(vertices), int(triangles));
                else if(filesize >= 0)
                    conoutf(CON_INFO, "adaptive mesh bake: %d vertices, %d triangles, ADM %.3f MiB", int(vertices), int(triangles),
                            filesize/(1024.0f*1024.0f));
                else conoutf(CON_ERROR, "adaptive mesh: geometry generation completed, but the ADM sidecar was not saved");
            }
            loadedbatches.clear();
            mapbatches.clear();
            mapcacheusable = false;
        }

        void beginworld()
        {
            worldboundsvalid = false;
            worldstats.reset();
            worldboundaries.clear();
            worldbatches.clear();
            worldbasevertices.clear();
            worldsourcevertices = 0;
        }

        void registersurface(VSlot &vslot, VSlot *layer, int layermask, const vector<::vertex> &vertices, const vector<uint> &indices)
        {
            if(!::adaptivemesh || mapbakedeferred || indices.empty()) return;
            bool cachehit = false;
            const VSlot *primary = projectionvslot(vslot, layer, layermask, NULL, &cachehit, false);
            float coverage = 0.0f;
            int validsurfaces = 0;
            for(int i = 0; primary && i + 2 < indices.length(); i += 3)
            {
                if(!vertices.inrange(size_t(indices[i])) || !vertices.inrange(size_t(indices[i + 1])) ||
                   !vertices.inrange(size_t(indices[i + 2])))
                    continue;
                const ::vertex &a = vertices[indices[i]], &b = vertices[indices[i + 1]], &c = vertices[indices[i + 2]];
                int dimension = clamp(int(a.tc.z), 0, 2);
                float area = 0.5f*fabsf(uvarea(materialuv(*primary, a.pos, dimension), materialuv(*primary, b.pos, dimension),
                                                materialuv(*primary, c.pos, dimension)));
                if(!std::isfinite(area) || area <= 1e-10f) continue;
                coverage += area;
                validsurfaces++;
            }
            bool valid = primary && validsurfaces > 0 && std::isfinite(coverage) && coverage > 1e-10f;
            worldsourcevertices = max(worldsourcevertices, vertices.length());
            worldbatches.push_back(batchrequest(vslot, layer, layermask, vertices, indices, coverage, valid, cachehit));
            batchrequest &request = worldbatches.back();
            request.signature = batchsignature(vslot, layer, layermask, vertices, indices, primary);
            if(mapcacheusable)
            {
                if(loadedbatchcursor < loadedbatches.size())
                {
                    const cachedbatch &cached = loadedbatches[loadedbatchcursor++];
                    if(cached.signature == request.signature && cached.sourceindices == request.sourceindices &&
                       cached.sourcevertices == request.sourcevertices)
                        loadcachedbatch(request, cached);
                    else mapcacheusable = false;
                }
                else mapcacheusable = false;
            }

            if(layermask&LAYER_BOTTOM && layer) return;
            const VSlot *base, *secondary;
            materiallayers(vslot, layer, layermask, base, secondary);
            (void)secondary;
            boundaryincident material;
            material.slot = primary ? primary->slot : base->slot;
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
            int seamstart = getclockmillis();
            for(std::map<boundarykey, boundaryinfo>::iterator entry = worldboundaries.begin(); entry != worldboundaries.end(); ++entry)
            {
                boundaryinfo &boundary = entry->second;
                boundary.policy = BOUNDARY_ATTENUATE;
                if(boundary.incidents.size() >= 2) worldstats.sharededges++;
                if(boundary.incidents.size() == 2)
                {
                    const boundaryincident &a = boundary.incidents[0], &b = boundary.incidents[1];
                    bool materialmatch = a.adaptive && b.adaptive && a.slot == b.slot && fabsf(a.scale - b.scale) <= 1e-6f &&
                                         fabsf(a.bias - b.bias) <= 1e-6f;
                    bool uvmatch = closeuv(a.uv[0], b.uv[0]) && closeuv(a.uv[1], b.uv[1]);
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
            mapseammillis += max(getclockmillis() - seamstart, 0);
            bakeworld();
        }

        static bool generatebatch(VSlot &vslot, VSlot *layer, int layermask, vector<::vertex> &vertices, vector<uint> &indices, int maxindices,
                                  int &debugstate)
        {
            worldstatistics &stats = activegeneration ? activegeneration->stats : worldstats;
            std::vector<basevertex> &basevertices = activegeneration ? activegeneration->basevertices : worldbasevertices;
            bool &boundsvalid = activegeneration ? activegeneration->boundsvalid : worldboundsvalid;
            vec &boundsmin = activegeneration ? activegeneration->boundsmin : worldboundsmin,
                &boundsmax = activegeneration ? activegeneration->boundsmax : worldboundsmax;
            debugstate = DEBUG_INELIGIBLE;
            if(indices.empty()) return false;

            int start = getclockmillis(), originaltriangles = indices.length()/3, eligibilityreason = worldstatistics::REASON_NONE;
            stats.sourcebatches++;
            stats.surfaces += originaltriangles;
            stats.originaltriangles += originaltriangles;
            bool cachehit = false;
            for(size_t i = 0; i < worldbatches.size(); ++i) if(worldbatches[i].indices == &indices)
            {
                cachehit = worldbatches[i].cachehit;
                break;
            }
            const VSlot *primary = projectionvslot(vslot, layer, layermask, &eligibilityreason);
            if(!primary)
            {
                stats.ineligiblesurfaces += originaltriangles;
                stats.reasons[eligibilityreason] += originaltriangles;
                reportbatchfailure(vslot, originaltriangles, eligibilityreason, false);
                return false;
            }

            stats.heightmappedsurfaces += originaltriangles;
            materialmesh &material = loadmaterialmesh(*primary);
            float amplitudescale, amplitudebias;
            if(!displacementparams(*primary, amplitudescale, amplitudebias))
            {
                stats.failedsurfaces += originaltriangles;
                stats.reasons[worldstatistics::REASON_NO_DISPLACEMENT] += originaltriangles;
                debugstate = DEBUG_FAILED;
                reportbatchfailure(*primary, originaltriangles, worldstatistics::REASON_NO_DISPLACEMENT, true);
                return false;
            }

            const mesh &geometry = budgetmesh(material, adaptivemeshmaxtris);
            if(geometry.indices.empty())
            {
                stats.failedsurfaces += originaltriangles;
                stats.reasons[worldstatistics::REASON_HEIGHTMAP_LOAD] += originaltriangles;
                debugstate = DEBUG_FAILED;
                reportbatchfailure(*primary, originaltriangles, worldstatistics::REASON_HEIGHTMAP_LOAD, true);
                return false;
            }

            std::vector<::vertex> projectedvertices;
            std::vector<vec> projectedbases;
            std::vector<uint> projectedindices;
            std::vector<uint> fallbackindices;
            std::map<projectedkey, uint> vertexmap;
            projectedvertices.reserve(size_t(originaltriangles)*geometry.vertices.size());
            projectedindices.reserve(min(size_t(maxindices), size_t(originaltriangles)*geometry.indices.size()));
            int appliedsources = 0, failedsources = 0;

            for(int sourceindex = 0; sourceindex < originaltriangles; ++sourceindex)
            {
                if(activegeneration && bakecanceled) return false;
                int sourceoffset = sourceindex*3, failurereason = worldstatistics::REASON_NONE;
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
                    loopk(3) if(!std::isfinite(sourceuv[k].x) || !std::isfinite(sourceuv[k].y)) failurereason = worldstatistics::REASON_INVALID_UV;
                    if(!std::isfinite(area) || fabsf(area) <= 1e-10f) failurereason = worldstatistics::REASON_INVALID_UV;
                }

                if(failurereason == worldstatistics::REASON_NONE)
                {
                    uvmin = uvmax = sourceuv[0];
                    loopk(3) { uvmin.min(sourceuv[k]); uvmax.max(sourceuv[k]); }
                    float area = uvarea(sourceuv[0], sourceuv[1], sourceuv[2]), winding = area < 0.0f ? -1.0f : 1.0f;
                    int minx = int(floorf(uvmin.x)), maxx = max(int(ceilf(uvmax.x)) - 1, int(floorf(uvmin.x))),
                        miny = int(floorf(uvmin.y)), maxy = max(int(ceilf(uvmax.y)) - 1, int(floorf(uvmin.y)));

                    for(int tiley = miny; tiley <= maxy && failurereason == worldstatistics::REASON_NONE; ++tiley)
                        for(int tilex = minx; tilex <= maxx && failurereason == worldstatistics::REASON_NONE; ++tilex)
                            for(size_t meshindex = 0; meshindex + 2 < geometry.indices.size(); meshindex += 3)
                            {
                                std::vector<clipvertex> polygon;
                                polygon.reserve(6);
                                loopk(3)
                                {
                                    const renderer::adaptivemesh::vertex &input = geometry.vertices[geometry.indices[meshindex + k]];
                                    polygon.push_back(clipvertex(vec2(input.texcoord).add(vec2(float(tilex), float(tiley))), input.height));
                                }
                                loopk(3)
                                {
                                    clipedge(polygon, sourceuv[k], sourceuv[(k + 1)%3], winding);
                                    if(polygon.size() < 3) break;
                                }
                                if(polygon.size() < 3) continue;

                                std::vector<uint> polygonindices;
                                std::vector<bool> polygonconstraints;
                                polygonindices.reserve(polygon.size());
                                polygonconstraints.reserve(polygon.size());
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
                                    vec baseposition(output.pos);
                                    bool constrained = constrainvertex(output.pos, source) || repeatboundary(clipped.uv, geometry);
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
                                    output.norm = source[0]->norm;
                                    output.tangent = source[0]->tangent;
                                    uint outputindex = uint(projectedvertices.size());
                                    projectedvertices.push_back(output);
                                    projectedbases.push_back(baseposition);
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
                                    if(projectedindices.size() + fallbackindices.size() + 3 > size_t(maxindices))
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
                    projectedbases.resize(vertexstart);
                    projectedindices.resize(indexstart);
                    stats.constrainedvertices = constrainedstart;
                    stats.transitiontriangles = transitionstart;
                    loopk(3) fallbackindices.push_back(indices[sourceoffset + k]);
                    stats.failedsurfaces++;
                    stats.fallbacktriangles++;
                    stats.reasons[failurereason]++;
                    failedsources++;
                    if(adaptivemeshdebug >= 1 && !activegeneration)
                        conoutf(CON_WARN, "adaptive surface: vslot %d slot %d triangle %d failed: %s, UV [%.6g %.6g]-[%.6g %.6g]",
                                primary->index, primary->slot ? primary->slot->index : -1, sourceindex, reasonname(failurereason),
                                uvmin.x, uvmin.y, uvmax.x, uvmax.y);
                }
                else
                {
                    appliedsources++;
                    stats.adaptedsurfaces++;
                    if(adaptivemeshdebug >= 1 && !activegeneration)
                    {
                        const vec &first = projectedvertices[projectedindices[indexstart]].pos;
                        vec projectedmin(first), projectedmax(first);
                        for(size_t i = indexstart + 1; i < projectedindices.size(); ++i)
                        {
                            projectedmin.min(projectedvertices[projectedindices[i]].pos);
                            projectedmax.max(projectedvertices[projectedindices[i]].pos);
                        }
                        conoutf(CON_INFO, "adaptive surface: vslot %d slot %d triangle %d applied, cache %s, UV [%.6g %.6g]-[%.6g %.6g], "
                                "bounds [%.6g %.6g %.6g]-[%.6g %.6g %.6g], %d triangles", primary->index,
                                primary->slot ? primary->slot->index : -1, sourceindex, cachehit ? "hit" : "miss", uvmin.x, uvmin.y, uvmax.x,
                                uvmax.y, projectedmin.x, projectedmin.y, projectedmin.z, projectedmax.x, projectedmax.y, projectedmax.z,
                                int((projectedindices.size() - indexstart)/3));
                    }
                }
            }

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
            for(size_t i = 0; i < projectedvertices.size(); ++i)
            {
                vertices.add(projectedvertices[i]);
                basevertices.push_back(basevertex(vertexbase + int(i), projectedbases[i]));
            }
            indices.setsize(0);
            for(size_t i = 0; i < projectedindices.size(); ++i) indices.add(uint(vertexbase) + projectedindices[i]);
            for(size_t i = 0; i < fallbackindices.size(); ++i) indices.add(fallbackindices[i]);

            debugstate = failedsources ? DEBUG_PARTIAL : DEBUG_APPLIED;
            if(failedsources) stats.partialbatches++;
            stats.adaptivetriangles += int(projectedindices.size()/3);
            stats.generationmillis += max(getclockmillis() - start, 0);
            stats.memorybytes += projectedvertices.size()*sizeof(::vertex) + projectedindices.size()*sizeof(uint);
            for(size_t i = 0; i < projectedvertices.size(); ++i)
            {
                if(!boundsvalid)
                {
                    boundsmin = boundsmax = projectedvertices[i].pos;
                    boundsvalid = true;
                }
                else
                {
                    boundsmin.min(projectedvertices[i].pos);
                    boundsmax.max(projectedvertices[i].pos);
                }
            }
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

        namespace
        {
            static Uint32 bakeprogresstimer(Uint32 interval, void *param)
            {
                checkbakeprogress = true;
                return interval;
            }

            static void showbakeprogress(int processed, int surfaces, int vertices, int triangles)
            {
                int total = baketotaljobs, elapsed = max(getclockmillis() - bakestartmillis, 0);
                float progress = total ? clamp(processed/float(total), 0.0f, 1.0f) : 1.0f;
                int remaining = processed > 0 ? int((double(elapsed)*(total - processed))/processed) : 0;
                defformatstring(text, "%d%% - %d workers, %d of %d surfaces, %d vertices, %d triangles, %.1fs elapsed, %.1fs remaining",
                                int(progress*100), bakeworkers, surfaces, baketotalsurfaces, vertices, triangles, elapsed/1000.0f,
                                remaining/1000.0f);
                renderprogress(progress, text);
                if(interceptkey(SDLK_ESCAPE)) bakecanceled = true;
                checkbakeprogress = false;
            }

            struct hmmworker
            {
                SDL_Thread *thread;

                hmmworker() : thread(NULL) {}

                bool next()
                {
                    SDL_LockMutex(bakemutex);
                    if(bakecanceled || hmmqueue.empty())
                    {
                        SDL_UnlockMutex(bakemutex);
                        return false;
                    }
                    int materialindex = hmmqueue.back();
                    hmmqueue.pop_back();
                    SDL_UnlockMutex(bakemutex);
                    generationcontext context;
                    activegeneration = &context;
                    generatematerialmesh(materialmeshes[materialindex]);
                    activegeneration = NULL;
                    SDL_LockMutex(bakemutex);
                    hmmprocessed++;
                    SDL_UnlockMutex(bakemutex);
                    return !bakecanceled;
                }

                static int run(void *data)
                {
                    hmmworker *worker = (hmmworker *)data;
                    while(worker->next());
                    return 0;
                }
            };

            static void generateheightmaps(int workers)
            {
                hmmqueue.clear();
                for(int i = int(materialmeshes.size()) - 1; i >= 0; --i)
                    if(materialmeshes[i].loaded && !materialmeshes[i].generated) hmmqueue.push_back(i);
                if(hmmqueue.empty()) return;
                hmmprocessed = 0;
                hmmtotal = int(hmmqueue.size());
                int count = min(workers, int(hmmqueue.size()));
                renderprogress(0, "triangulating adaptive heightmaps");
                if(count <= 1)
                {
                    hmmworker worker;
                    while(worker.next());
                }
                else
                {
                    vector<hmmworker *> workers;
                    loopi(count)
                    {
                        hmmworker *worker = workers.add(new hmmworker);
                        worker->thread = SDL_CreateThread(hmmworker::run, "adaptive HMM bake", worker);
                    }
                    while(!bakecanceled)
                    {
                        SDL_Delay(50);
                        SDL_LockMutex(bakemutex);
                        int processed = hmmprocessed;
                        SDL_UnlockMutex(bakemutex);
                        float progress = hmmtotal ? processed/float(hmmtotal) : 1.0f;
                        defformatstring(text, "triangulating heightmaps: %d of %d (%d workers)", processed, hmmtotal, count);
                        renderprogress(progress, text);
                        if(interceptkey(SDLK_ESCAPE)) bakecanceled = true;
                        if(processed >= hmmtotal) break;
                    }
                    if(bakecanceled)
                    {
                        SDL_LockMutex(bakemutex);
                        hmmqueue.clear();
                        SDL_UnlockMutex(bakemutex);
                    }
                    loopv(workers) SDL_WaitThread(workers[i]->thread, NULL);
                    workers.deletecontents();
                }
            }

            struct bakeworker
            {
                SDL_Thread *thread;
                vector<::vertex> vertices;
                vector<uint> indices;

                bakeworker() : thread(NULL) {}

                bool next()
                {
                    SDL_LockMutex(bakemutex);
                    if(bakecanceled || bakequeue.empty())
                    {
                        SDL_UnlockMutex(bakemutex);
                        return false;
                    }
                    int requestindex = bakequeue.back();
                    bakequeue.pop_back();
                    SDL_UnlockMutex(bakemutex);

                    batchrequest &request = worldbatches[requestindex];
                    vertices = *request.vertices;
                    indices = *request.indices;
                    generationcontext context;
                    activegeneration = &context;
                    bool adaptive = generatebatch(*request.vslot, request.layer, request.layermask, vertices, indices, INT_MAX, request.debugstate);
                    activegeneration = NULL;

                    request.stats = context.stats;
                    request.boundsvalid = context.boundsvalid;
                    request.boundsmin = context.boundsmin;
                    request.boundsmax = context.boundsmax;
                    request.adaptive = adaptive && !bakecanceled;
                    if(request.adaptive)
                    {
                        request.generatedvertices.assign(vertices.getbuf() + request.sourcevertices, vertices.getbuf() + vertices.length());
                        request.generatedbases.resize(request.generatedvertices.size());
                        for(size_t i = 0; i < request.generatedvertices.size(); ++i) request.generatedbases[i] = request.generatedvertices[i].pos;
                        for(size_t i = 0; i < context.basevertices.size(); ++i)
                        {
                            int index = context.basevertices[i].index - request.sourcevertices;
                            if(index >= 0 && size_t(index) < request.generatedbases.size())
                                request.generatedbases[index] = context.basevertices[i].base;
                        }
                        request.generatedindices.reserve(indices.length());
                        loopv(indices)
                        {
                            uint index = indices[i];
                            request.generatedindices.push_back(index >= uint(request.sourcevertices) ?
                                                               0x80000000U | (index - request.sourcevertices) : index);
                        }
                    }
                    if(request.adaptive && !validbatchgeometry(request.sourceindices, request.sourcevertices, request.debugstate,
                                                               request.generatedvertices, request.generatedbases, request.generatedindices))
                    {
                        request.generatedvertices.clear();
                        request.generatedbases.clear();
                        request.generatedindices.clear();
                        request.adaptive = false;
                        request.debugstate = DEBUG_FAILED;
                    }
                    request.complete = !bakecanceled;

                    SDL_LockMutex(bakemutex);
                    bakeprocessed++;
                    bakeprocessedsurfaces += request.sourceindices/3;
                    bakevertices += int(request.generatedvertices.size());
                    baketriangles += int(request.generatedindices.size()/3);
                    SDL_UnlockMutex(bakemutex);
                    return !bakecanceled;
                }

                static int run(void *data)
                {
                    bakeworker *worker = (bakeworker *)data;
                    while(worker->next());
                    return 0;
                }
            };

            static void bakeworld()
            {
                if(!::adaptivemesh || mapbakedeferred || worldbatches.empty()) return;
                if(!bakemutex) bakemutex = SDL_CreateMutex();
                bakequeue.clear();
                for(int i = int(worldbatches.size()) - 1; i >= 0; --i) if(!worldbatches[i].complete) bakequeue.push_back(i);
                if(bakequeue.empty()) return;
                std::sort(bakequeue.begin(), bakequeue.end(), [](int a, int b)
                {
                    double costa = worldbatches[a].sourceindices*max(worldbatches[a].coverage, 1.0f);
                    double costb = worldbatches[b].sourceindices*max(worldbatches[b].coverage, 1.0f);
                    return costa != costb ? costa < costb : a > b;
                });
                baketotaljobs = int(bakequeue.size());
                baketotalsurfaces = 0;
                for(size_t i = 0; i < bakequeue.size(); ++i) baketotalsurfaces += worldbatches[bakequeue[i]].sourceindices/3;
                bakeprocessed = bakeprocessedsurfaces = bakevertices = baketriangles = 0;
                bakecanceled = checkbakeprogress = false;
                bakestartmillis = getclockmillis();
                bakeworkers = max(adaptivemeshthreads > 0 ? adaptivemeshthreads : numcpus, 1);
                bakeworkers = min(bakeworkers, max(int(bakequeue.size()), 1));
                mapworkerpeak = max(mapworkerpeak, bakeworkers);
                SDL_TimerID timer = SDL_AddTimer(250, bakeprogresstimer, NULL);
                int hmmstart = getclockmillis();
                generateheightmaps(bakeworkers);
                maphmmmillis += max(getclockmillis() - hmmstart, 0);
                int worldstart = getclockmillis();

                if(!bakecanceled && bakeworkers <= 1)
                {
                    bakeworker worker;
                    while(worker.next())
                        if(checkbakeprogress) showbakeprogress(bakeprocessed, bakeprocessedsurfaces, bakevertices, baketriangles);
                }
                else if(!bakecanceled)
                {
                    vector<bakeworker *> workers;
                    loopi(bakeworkers)
                    {
                        bakeworker *worker = workers.add(new bakeworker);
                        worker->thread = SDL_CreateThread(bakeworker::run, "adaptive mesh bake", worker);
                    }
                    showbakeprogress(0, 0, 0, 0);
                    while(!bakecanceled)
                    {
                        SDL_Delay(50);
                        SDL_LockMutex(bakemutex);
                        int processed = bakeprocessed, surfaces = bakeprocessedsurfaces, vertices = bakevertices, triangles = baketriangles;
                        bool finished = processed >= baketotaljobs;
                        SDL_UnlockMutex(bakemutex);
                        if(checkbakeprogress || finished) showbakeprogress(processed, surfaces, vertices, triangles);
                        if(finished) break;
                    }
                    SDL_LockMutex(bakemutex);
                    bakequeue.clear();
                    SDL_UnlockMutex(bakemutex);
                    loopv(workers) SDL_WaitThread(workers[i]->thread, NULL);
                    workers.deletecontents();
                }
                if(timer) SDL_RemoveTimer(timer);
                mapworldmillis += max(getclockmillis() - worldstart, 0);
                if(bakecanceled)
                {
                    mapbakecanceled = true;
                    for(size_t i = 0; i < worldbatches.size(); ++i)
                    {
                        worldbatches[i].generatedvertices.clear();
                        worldbatches[i].generatedbases.clear();
                        worldbatches[i].generatedindices.clear();
                        worldbatches[i].complete = worldbatches[i].adaptive = false;
                    }
                    conoutf(CON_WARN, "adaptive mesh bake aborted; preserving source geometry");
                }
            }

            static void mergebatchstatistics(const worldstatistics &source)
            {
                int previousadapted = worldstats.adaptedsurfaces;
                worldstats.surfaces += source.surfaces;
                worldstats.adaptedsurfaces += source.adaptedsurfaces;
                worldstats.partialbatches += source.partialbatches;
                worldstats.failedsurfaces += source.failedsurfaces;
                worldstats.ineligiblesurfaces += source.ineligiblesurfaces;
                worldstats.heightmappedsurfaces += source.heightmappedsurfaces;
                worldstats.sourcebatches += source.sourcebatches;
                worldstats.originaltriangles += source.originaltriangles;
                worldstats.adaptivetriangles += source.adaptivetriangles;
                worldstats.fallbacktriangles += source.fallbacktriangles;
                worldstats.generationmillis += source.generationmillis;
                worldstats.constrainedvertices += source.constrainedvertices;
                worldstats.transitiontriangles += source.transitiontriangles;
                loopi(worldstatistics::REASON_COUNT) worldstats.reasons[i] += source.reasons[i];
                worldstats.memorybytes += source.memorybytes;
                if(source.adaptedsurfaces)
                {
                    if(!previousadapted)
                    {
                        worldstats.mindisplacement = source.mindisplacement;
                        worldstats.maxdisplacement = source.maxdisplacement;
                    }
                    else
                    {
                        worldstats.mindisplacement = min(worldstats.mindisplacement, source.mindisplacement);
                        worldstats.maxdisplacement = max(worldstats.maxdisplacement, source.maxdisplacement);
                    }
                }
            }
        }

        bool triangulate(VSlot &vslot, VSlot *layer, int layermask, vector<::vertex> &vertices, vector<uint> &indices, int maxindices,
                         int &debugstate)
        {
            batchrequest *request = NULL;
            for(size_t i = 0; i < worldbatches.size(); ++i) if(worldbatches[i].indices == &indices)
            {
                request = &worldbatches[i];
                break;
            }
            if(!request || !request->complete)
            {
                debugstate = DEBUG_INELIGIBLE;
                return false;
            }
            debugstate = request->debugstate;
            mergebatchstatistics(request->stats);
            if(!request->adaptive) return false;
            if(request->generatedindices.size() > size_t(maxindices) || vertices.length() + request->generatedvertices.size() > INT_MAX)
            {
                debugstate = DEBUG_FAILED;
                return false;
            }

            int vertexbase = vertices.length();
            for(size_t i = 0; i < request->generatedvertices.size(); ++i)
            {
                vertices.add(request->generatedvertices[i]);
                worldbasevertices.push_back(basevertex(vertexbase + int(i), request->generatedbases[i]));
            }
            indices.setsize(0);
            for(size_t i = 0; i < request->generatedindices.size(); ++i)
            {
                uint index = request->generatedindices[i];
                indices.add(index&0x80000000U ? uint(vertexbase) + (index&0x7FFFFFFFU) : index);
            }
            if(request->boundsvalid)
            {
                if(!worldboundsvalid)
                {
                    worldboundsmin = request->boundsmin;
                    worldboundsmax = request->boundsmax;
                    worldboundsvalid = true;
                }
                else
                {
                    worldboundsmin.min(request->boundsmin);
                    worldboundsmax.max(request->boundsmax);
                }
            }
            return true;
        }

        void endworld(vector<::vertex> &vertices, vtxarray *va)
        {
            int finalizestart = getclockmillis();
            loopv(vertices) vertices[i].basepos = vertices[i].pos;
            for(size_t i = 0; i < worldbasevertices.size(); ++i)
            {
                const basevertex &vertex = worldbasevertices[i];
                if(vertices.inrange(vertex.index)) vertices[vertex.index].basepos = vertex.base;
            }
            if(va && !worldbasevertices.empty()) regioncaches[va].adaptivevertices = int(worldbasevertices.size());
            if(worldboundsvalid && va)
            {
                va->geommin.min(ivec(int(floorf(worldboundsmin.x)), int(floorf(worldboundsmin.y)), int(floorf(worldboundsmin.z))));
                va->geommax.max(ivec(int(ceilf(worldboundsmax.x)), int(ceilf(worldboundsmax.y)), int(ceilf(worldboundsmax.z))));
            }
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
            for(size_t i = 0; i < worldbatches.size(); ++i)
            {
                if(!worldbatches[i].complete) mapbakecanceled = true;
                else mapbatches.push_back(storecachedbatch(worldbatches[i]));
            }
            mapfinalizemillis += max(getclockmillis() - finalizestart, 0);
        }

        void cacheelement(vtxarray *va, int index, const vector<uint> &adaptiveindices, const vector<uint> &originalindices)
        {
            if(!va || index < 0) return;
            std::unordered_map<vtxarray *, regioncache>::iterator found = regioncaches.find(va);
            if(found == regioncaches.end()) return;
            regioncache &cache = found->second;
            if(cache.elements.size() <= size_t(index)) cache.elements.resize(index + 1);
            cachedelement &element = cache.elements[index];
            if(adaptiveindices.length())
                element.adaptiveindices.assign(adaptiveindices.getbuf(), adaptiveindices.getbuf() + adaptiveindices.length());
            else element.adaptiveindices.clear();
            if(originalindices.length())
                element.originalindices.assign(originalindices.getbuf(), originalindices.getbuf() + originalindices.length());
            else element.originalindices.clear();
            cache.activeindices += adaptiveindices.length();
            cache.originalindices += originalindices.length();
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
                memory += cache.adaptivevertices*sizeof(vec) + cache.indexcapacity*sizeof(uint);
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
            return ::adaptivemesh ? max(fabsf(worldstats.mindisplacement), fabsf(worldstats.maxdisplacement)) : 0.0f;
        }

        const mesh &lastmesh() { return inspectedmesh; }
        const statistics &laststatistics() { return inspectedstats; }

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
ICOMMAND(adaptivemeshstats, "", (), renderer::adaptivemesh::printstatistics(renderer::adaptivemesh::laststatistics()));
ICOMMAND(adaptivemeshexport, "s", (char *filename), renderer::adaptivemesh::exportobj(filename));
