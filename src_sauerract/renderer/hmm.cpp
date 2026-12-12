/*
 * The HMM triangulation is derived from hmm by Michael Fogleman:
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

#include "hmm.h"
#include "shadows/shadows.h"

extern int smbbcull, smdistcull;
#include "../engine/geometryprofile.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

extern int filltjoints;

static constexpr int maxmeshquality = 2;
static constexpr int defaultmaxtris = 4096;
static constexpr int defaultmaxtexsize = 512;
static constexpr int maxheightmapdimension = 1 << 13;
static constexpr float maxglobalthreshold = 1.0f/Slot::defaulthmmthreshold;

namespace renderer
{
    namespace hmm
    {
        static void generationchanged(bool rebuild);
        static void pendinggenerationchanged();
        static void scalechanged();
        static void seamfadechanged();
    }
}

VARFP(hmm, 0, 0, 1, { if(filltjoints) renderer::hmm::refresh(); else allchanged(false, false); });
VARP(hmmshadowmaps, 0, 0, 1);
VARFP(hmmquality, 0, maxmeshquality, maxmeshquality, renderer::hmm::generationchanged(true));
VARFP(hmmmaxtris, 256, defaultmaxtris, 1<<20, renderer::hmm::generationchanged(true));
VARFP(hmmmaxtexsize, 16, defaultmaxtexsize, maxheightmapdimension, renderer::hmm::generationchanged(true));
FVARFP(hmmglobalthreshold, 0.0f, 1.0f, maxglobalthreshold, renderer::hmm::generationchanged(true));
FVARFP(hmmglobalscale, 0.0f, 1.0f, 8.0f, renderer::hmm::scalechanged());
VARF(hmmqualitypending, 0, maxmeshquality, maxmeshquality, renderer::hmm::pendinggenerationchanged());
VARF(hmmmaxtrispending, 2, defaultmaxtris, 1<<20, renderer::hmm::pendinggenerationchanged());
FVARF(hmmglobalthresholdpending, 0.0f, 1.0f, maxglobalthreshold, renderer::hmm::pendinggenerationchanged());
FVARP(hmmdistance, 0.0f, 256.0f, 1.0e6f);
FVARP(hmmfadedistance, 0.0f, 192.0f, 1.0e6f);
FVARP(hmmhysteresis, 0.0f, 0.0f, 1.0e6f);
FVARP(hmmprefetchdistance, 0.0f, 0.0f, 1.0e6f);
FVARFP(hmmseamfade, 0.0f, 4.0f, 1024.0f, renderer::hmm::seamfadechanged());
// 0 off, 1 HMM triangle outlines, 2 displacement height maps, 3 seam edges.
VARP(hmmdebug, 0, 0, 3);
VAR(hmmprofile, 0, 0, 1);
VARP(hmmthreads, 0, 0, 64);
extern bvec outlinecolour;
extern int dtoutline;

namespace renderer
{
    namespace hmm
    {
        namespace
        {
            struct point
            {
                int x, y;

                point() : x(0), y(0) {}
                point(int x, int y) : x(x), y(y) {}

                bool operator==(const point &other) const { return x == other.x && y == other.y; }

                bool operator<(const point &other) const
                {
                    return x < other.x || (x == other.x && y < other.y);
                }
            };

            struct heightfield
            {
                int width, height;
                std::vector<float> values;

                static int wrap(int coordinate, int period)
                {
                    int remainder = coordinate%period;
                    return remainder < 0 ? remainder + period : remainder;
                }

                point wrap(const point &p) const
                {
                    return point(wrap(p.x, width), wrap(p.y, height));
                }

                size_t offset(const point &p) const
                {
                    point wrapped = wrap(p);
                    return size_t(wrapped.y)*width + wrapped.x;
                }

                float at(const point &p) const
                {
                    return values[offset(p)];
                }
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

            struct boundarypoint
            {
                int64_t coordinate[3];

                boundarypoint() { coordinate[0] = coordinate[1] = coordinate[2] = 0; }
                boundarypoint(const vec &position)
                {
                    loopk(3) coordinate[k] = int64_t(floor(double(position[k])*4096.0 + 0.5));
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

                bool operator==(const boundarykey &other) const
                {
                    return endpoints[0] == other.endpoints[0] && endpoints[1] == other.endpoints[1];
                }
            };

            struct boundaryhash
            {
                size_t operator()(const boundarypoint &point) const
                {
                    size_t hash = 2166136261u;
                    loopk(3) hash = (hash ^ size_t(point.coordinate[k]))*16777619u;
                    return hash;
                }

                size_t operator()(const boundarykey &key) const
                {
                    return (*this)(key.endpoints[0])*16777619u ^ (*this)(key.endpoints[1]);
                }
            };

            struct sourcemesh
            {
                struct vertex
                {
                    vec2 uv;
                    float height;
                    vec2 phase, repeat;

                    void setsample(const point &p, int width, int height)
                    {
                        int x = heightfield::wrap(p.x, width), y = heightfield::wrap(p.y, height);
                        phase = vec2((x + 0.5f)/width, (y + 0.5f)/height);
                        repeat = vec2(float((p.x - x)/width), float((p.y - y)/height));
                        uv = vec2(repeat).add(phase);
                    }
                };

                struct uvnode
                {
                    vec2 lo, hi;
                    uint first, count, right;
                };

                std::vector<vertex> vertices;
                std::vector<uint> indices;
                std::vector<uvnode> uvnodes;
                std::vector<uint> uvtriangles;
                float minheight = 0, maxheight = 0, remainingerror = 0;

                size_t memoryusage() const
                {
                    return sizeof(*this) + vertices.capacity()*sizeof(vertex) + (indices.capacity() + uvtriangles.capacity())*sizeof(uint) +
                           uvnodes.capacity()*sizeof(uvnode);
                }

                void builduvindex()
                {
                    uvnodes.clear();
                    uvtriangles.resize(indices.size()/3);
                    std::iota(uvtriangles.begin(), uvtriangles.end(), 0u);
                    if(uvtriangles.empty()) return;

                    struct bounds
                    {
                        vec2 lo, hi;
                    };
                    std::vector<bounds> triangles(uvtriangles.size());
                    for(size_t i = 0; i < triangles.size(); ++i)
                    {
                        bounds &box = triangles[i];
                        box.lo = box.hi = vertices[indices[i*3]].uv;
                        loopk(2)
                        {
                            const vec2 &uv = vertices[indices[i*3 + k + 1]].uv;
                            box.lo.min(uv);
                            box.hi.max(uv);
                        }
                    }
                    auto build = [&](auto &self, uint first, uint count) -> uint
                    {
                        vec2 lo(FLT_MAX, FLT_MAX), hi(-FLT_MAX, -FLT_MAX);
                        for(uint i = first; i < first + count; ++i)
                        {
                            const bounds &box = triangles[uvtriangles[i]];
                            lo.min(box.lo);
                            hi.max(box.hi);
                        }
                        uint index = uint(uvnodes.size());
                        uvnodes.push_back({ lo, hi, first, count, 0 });
                        if(count > 12)
                        {
                            int axis = hi.x - lo.x >= hi.y - lo.y ? 0 : 1;
                            uint left = count/2;
                            auto start = uvtriangles.begin() + first;
                            std::nth_element(start, start + left, start + count, [&](uint a, uint b)
                            {
                                return triangles[a].lo[axis] + triangles[a].hi[axis] < triangles[b].lo[axis] + triangles[b].hi[axis];
                            });
                            self(self, first, left);
                            uint right = self(self, first + left, count - left);
                            uvnodes[index].right = right;
                        }
                        return index;
                    };
                    build(build, 0, uint(uvtriangles.size()));
                }
            };

            enum boundarypolicy
            {
                BOUNDARY_CONTINUOUS, BOUNDARY_ATTENUATE, BOUNDARY_VANILLA, BOUNDARY_REGION
            };

            struct boundaryincident
            {
                const sourcemesh *source;
                vec2 uv[2];
                bvec4 normal[2];
                vec planenormal;
                float scale, bias;
                bool reversed;
            };

            struct boundaryinfo
            {
                boundaryincident incidents[2];
                uint count = 0, hmmcount = 0;
                boundarypolicy policy = BOUNDARY_ATTENUATE;
            };

            struct surfaceregistration
            {
                const VSlot *vslot, *layer;
                int layermask;
                const vector<::vertex> *vertices;
                const vector<uint> *indices;
            };

            struct sourceentry;

            struct instance
            {
                // The spare components hold amplitude, bias and the material UV offset.
                vec4 origin, tangent, bitangent, normal;
                vec2 tile;
            };
            static_assert(offsetof(instance, tile) == 4*sizeof(vec4), "HMM instance attribute layout");

            struct instancebounds
            {
                vec bbmin, bbmax, offsetmin, offsetmax;
            };

            struct scaledbounds
            {
                instancebounds bounds;
                ivec bbmin, bbmax;

                void updatescale()
                {
                    vec lo = vec(bounds.offsetmin).mul(hmmglobalscale).add(bounds.bbmin);
                    vec hi = vec(bounds.offsetmax).mul(hmmglobalscale).add(bounds.bbmax);
                    bbmin = ivec(int(floorf(lo.x)), int(floorf(lo.y)), int(floorf(lo.z)));
                    bbmax = ivec(int(ceilf(hi.x)), int(ceilf(hi.y)), int(ceilf(hi.z)));
                }
            };

            struct instancegroup
            {
                scaledbounds extent;
                uint first, count;
                bool reversed;
            };

            struct instancebucket
            {
                instancebounds bounds;
                std::vector<instance> instances;
            };

            using instancebuckets = std::map<std::tuple<bool, int, int, int>, instancebucket>;

            struct cachedelement
            {
                std::shared_ptr<sourceentry> source;
                std::vector<instancegroup> groups;
                std::vector<scaledbounds> boundarygroups;
                int boundaryindices = 0;
            };

            static constexpr int boundarygroupindices = 3*1024;

            struct surfacebatch
            {
                std::shared_ptr<sourceentry> source;
                const Texture *heighttexture = NULL;
                vec4 sgen[3], tgen[3];
                std::vector<ushort> edges;
                int first = 0;
                float scale = 0, bias = 0;
                bool instanceable = false, authoredprojection = true;
                debugstate state = DEBUG_INELIGIBLE;

                vec2 uv(const vec &position, int dimension) const
                {
                    return vec2(sgen[dimension].dot(position), tgen[dimension].dot(position));
                }
            };

            struct stainreference
            {
                uint index;
                int tileelement = -1;
                bool reversed = false;
            };

            struct staintree
            {
                struct node
                {
                    vec lo, hi;
                    uint first, count, right;
                };

                std::vector<node> nodes;
                std::vector<stainreference> references;
            };

            struct stainmesh
            {
                staintree trees[2];
                std::vector<stainvertex> vertices;
                std::vector<uint> indices;
                std::vector<instance> instances;
            };

            struct regiongeometry
            {
                vector<::vertex> vertices;
                vector<uint> indices;
                std::vector<cachedelement> elements;
                std::vector<instance> instances;
                std::vector<elementset> draws;
                std::vector<std::pair<uint, bool>> debugvertices;
                size_t projectedbytes = 0, partialtiles = 0, boundaryindices = 0, visitedtriangles = 0;
                size_t correctedvertices = 0, insertedvertices = 0, seamtriangles = 0;
                uint64_t ticks = 0;
                uint maxvert = 0;
            };

            struct regionjob
            {
                std::atomic<bool> canceled{false}, finished{false};
                std::vector<surfacebatch> batches;
                regiongeometry mesh;
                stainmesh stains;
                std::unique_ptr<geometryprofile::measurements> profile;
                uint voffset = 0;
                int authoredverts = 0, opaqueelements = 0, blendelements = 0;
                float seamfade = 0;
                bool debugseams = false;
            };

            struct regioncache
            {
                std::vector<surfacebatch> batches;
                std::vector<cachedelement> elements;
                std::vector<elementset> authored, draws;
                std::vector<std::pair<::vertex, bool>> debugvertices;
                stainmesh stains;
                size_t seamcount = 0, correctedvertices = 0, insertedvertices = 0, seamtriangles = 0;
                std::shared_ptr<regionjob> job;
                GLuint buffers[3] = {};
                GLuint authoredvbo = 0, authoredebo = 0;
                int authoredtris = 0, authoredblendtris = 0;
                uint authoredoffset = 0, authoredmax = 0, hmmmax = 0;
                size_t instancecount = 0, partialtiles = 0, boundaryindices = 0, gpumemory = 0, uploaded = 0;
                ivec bbmin, bbmax, authoredmin, authoredmaxbounds;
                ivec authoredalphamin, authoredalphamax, authoredrefractmin, authoredrefractmax;
                vec hmmmin, hmmmaxbounds;
                float margin = 0;
                uint64_t generationticks = 0, shadowrevision = 0;
                bool active = false, prepared = false;
            };

            static std::unordered_map<const vtxarray *, regioncache> regioncaches;
            static uint64_t shadowrevision = 0;
            static int activeregions = 0;
            static std::vector<surfaceregistration> surfaces;
            static float builddisplacementmargin = 0;
            static std::unordered_map<vtxarray *, float> candidates;
            static std::vector<vtxarray *> preparing, resident;
            static size_t residentbytes = 0, streamedtriangles = 0, streamedjobs = 0;
            static std::vector<SDL_Thread *> workers;
            static SDL_mutex *joblock = NULL;
            static SDL_cond *jobready = NULL;
            static std::vector<std::shared_ptr<regionjob>> pending;
            static bool stopping = false;
            static bool bakecanceled = false;
            // These limits bound expansion work and keep indices well within the signed engine vector limits.
            static constexpr size_t regionvertexlimit = 1 << 20, regionindexlimit = 3 << 20;
            static constexpr uint64_t trianglevisitlimit = 1 << 23;

            static int edge(const point &a, const point &b, const point &c)
            {
                return (b.x - c.x)*(a.y - c.y) - (b.y - c.y)*(a.x - c.x);
            }

            static bool ownscircumcenter(const point &a, const point &b, const point &c, int width, int height)
            {
                // Assign whole faces by circumcenter. A face can extend into any adjoining repeat.
                int64_t bx = b.x - a.x, by = b.y - a.y, cx = c.x - a.x, cy = c.y - a.y;
                int64_t blen = bx*bx + by*by, clen = cx*cx + cy*cy, denominator = 2*(by*cx - bx*cy);
                int64_t x = a.x*denominator + by*clen - cy*blen, y = a.y*denominator + cx*blen - bx*clen;
                return x >= 0 && x < width*denominator && y >= 0 && y < height*denominator;
            }

            static candidate findcandidate(const heightfield &field, const point &p0, const point &p1, const point &p2)
            {
                point lo(min(p0.x, min(p1.x, p2.x)), min(p0.y, min(p1.y, p2.y)));
                point hi(max(p0.x, max(p1.x, p2.x)), max(p0.y, max(p1.y, p2.y)));
                int w00 = edge(p1, p2, lo), w01 = edge(p2, p0, lo), w02 = edge(p0, p1, lo);
                const int a01 = p1.y - p0.y, b01 = p0.x - p1.x;
                const int a12 = p2.y - p1.y, b12 = p1.x - p2.x;
                const int a20 = p0.y - p2.y, b20 = p2.x - p0.x;
                const int area = edge(p0, p1, p2);
                if(area == 0) return candidate();
                const float z0 = field.at(p0), z1 = (field.at(p1) - z0)/area, z2 = (field.at(p2) - z0)/area;
                float maxerror = 0;
                point best;
                for(int y = lo.y; y <= hi.y; ++y)
                {
                    const float *row = field.values.data() + size_t(heightfield::wrap(y, field.height))*field.width;
                    int dx = 0;
                    if(w00 < 0 && a12 > 0) dx = max(dx, -w00/a12);
                    if(w01 < 0 && a20 > 0) dx = max(dx, -w01/a20);
                    if(w02 < 0 && a01 > 0) dx = max(dx, -w02/a01);
                    int w0 = w00 + a12*dx, w1 = w01 + a20*dx, w2 = w02 + a01*dx;
                    int col = heightfield::wrap(lo.x + dx, field.width);
                    bool inside = false;
                    for(int x = lo.x + dx; x <= hi.x; ++x)
                    {
                        if(w0 >= 0 && w1 >= 0 && w2 >= 0)
                        {
                            inside = true;
                            float error = fabsf(z0 + z1*w1 + z2*w2 - row[col]);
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
                        if(++col == field.width) col = 0;
                    }
                    w00 += b12;
                    w01 += b20;
                    w02 += b01;
                }

                if(best == p0 || best == p1 || best == p2) maxerror = 0;
                return candidate(best, maxerror);
            }

            class triangulator
            {
                const heightfield &field;
                std::vector<point> points, candidates;
                std::vector<int> triangles, halfedges, queueindexes, queue, pending;
                std::vector<float> errors;
                std::vector<bool> occupied;
                int hints[9] = {};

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
                    int64_t incircle = dx*(ey*cp - bp*fy) - dy*(ex*cp - bp*fx) + ap*(ex*fy - ey*fx);
                    // Cocircular copies must choose the same diagonal regardless of insertion order.
                    if(incircle > 0 || (incircle == 0 && !(min(pa, pp) < min(pb, pc)))) return;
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
                        int a = triangles[base], b = triangles[base + 1], c = triangles[base + 2];
                        if(min(a, min(b, c)) < 4 || !ownscircumcenter(points[a], points[b], points[c], field.width, field.height)) continue;
                        candidate found = findcandidate(field, points[a], points[b], points[c]);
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

                int findtriangle(const point &p, int hint) const
                {
                    size_t count = triangles.size()/3;
                    for(size_t i = 0; i < count; ++i)
                    {
                        int base = hint*3, next = -1;
                        loopk(3) if(edge(points[triangles[base + k]], points[triangles[base + (k + 1)%3]], p) < 0)
                        {
                            next = halfedges[base + k];
                            break;
                        }
                        if(next < 0) break;
                        hint = next/3;
                    }
                    if(containspoint(hint, p)) return hint;
                    for(size_t i = 0; i < count; ++i) if(containspoint(int(i), p)) return int(i);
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
                }

                bool insertperiodic(const point &p)
                {
                    size_t index = field.offset(p);
                    if(occupied[index]) return false;
                    occupied[index] = true;
                    int copy = 0;
                    for(int y = -1; y <= 1; ++y) for(int x = -1; x <= 1; ++x, ++copy)
                    {
                        point site(p.x + x*field.width, p.y + y*field.height);
                        int triangle = findtriangle(site, hints[copy]);
                        if(triangle < 0) return false;
                        split(triangle, site);
                        hints[copy] = triangle;
                    }
                    flush();
                    return !queue.empty();
                }

            public:
                triangulator(const heightfield &field) : field(field), occupied(field.values.size()) {}

                stopreason run(float maxerror, int maxtriangles, const std::atomic<bool> *canceled)
                {
                    if(maxtriangles < 2) return STOP_INVALID_INPUT;
                    // Triangulate neighboring copies together so repeat lines impose no edges on the mesh.
                    int p0 = addpoint(point(-field.width - 1, -field.height - 1)), p1 = addpoint(point(2*field.width, -field.height - 1));
                    int p2 = addpoint(point(-field.width - 1, 2*field.height)), p3 = addpoint(point(2*field.width, 2*field.height));
                    int t0 = addtriangle(p3, p0, p2, -1, -1, -1);
                    addtriangle(p0, p3, p1, t0, -1, -1);
                    if(!insertperiodic(point(field.width/2, field.height/2))) return STOP_INVALID_INPUT;

                    for(;;)
                    {
                        if(canceled && *canceled) return STOP_INVALID_INPUT;
                        float error = errors[queue[0]];
                        if(error <= maxerror) return error == 0 ? STOP_EXACT : STOP_ERROR;
                        // Each new site adds two faces per period.
                        if(queue.size() + 2 > size_t(maxtriangles)) return STOP_TRIANGLE_BUDGET;
                        if(!insertperiodic(field.wrap(candidates[queue[0]]))) return STOP_INVALID_INPUT;
                    }
                }

                const std::vector<point> &getpoints() const { return points; }
                float remainingerror() const
                {
                    return errors[queue.front()];
                }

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
                    point p0(int(floorf(v0.texcoord.x*field.width)), int(floorf(v0.texcoord.y*field.height)));
                    point p1(int(floorf(v1.texcoord.x*field.width)), int(floorf(v1.texcoord.y*field.height)));
                    point p2(int(floorf(v2.texcoord.x*field.width)), int(floorf(v2.texcoord.y*field.height)));
                    int area = edge(p0, p1, p2);
                    point lo(min(p0.x, min(p1.x, p2.x)), min(p0.y, min(p1.y, p2.y)));
                    point hi(max(p0.x, max(p1.x, p2.x)), max(p0.y, max(p1.y, p2.y)));
                    for(int y = lo.y; y <= hi.y; ++y) for(int x = lo.x; x <= hi.x; ++x)
                    {
                        point p(x, y);
                        int w0 = edge(p1, p2, p), w1 = edge(p2, p0, p), w2 = edge(p0, p1, p);
                        if(w0 < 0 || w1 < 0 || w2 < 0) continue;
                        float interpolated = (field.at(p0)*w0 + field.at(p1)*w1 + field.at(p2)*w2)/float(area);
                        size_t sample = field.offset(p);
                        float error = fabsf(interpolated - field.values[sample]);
                        output.triangleerrors[i] = max(output.triangleerrors[i], error);
                        sampleerrors[sample] = max(sampleerrors[sample], error);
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

            static void wrapnormals(const sourcemesh &source, std::vector<vec> &normals)
            {
                std::map<std::pair<float, float>, vec> sums;
                for(size_t i = 0; i < normals.size(); ++i)
                {
                    const vec2 &phase = source.vertices[i].phase;
                    sums.emplace(std::make_pair(phase.x, phase.y), vec(0, 0, 0)).first->second.add(normals[i]);
                }
                for(size_t i = 0; i < normals.size(); ++i)
                {
                    const vec2 &phase = source.vertices[i].phase;
                    normals[i] = sums.at(std::make_pair(phase.x, phase.y));
                }
            }

            static void generatenormals(const sourcemesh &source, mesh &output)
            {
                std::vector<vec> normals(output.vertices.size(), vec(0, 0, 0));
                loopi(int(output.indices.size()/3))
                {
                    uint ia = output.indices[i*3], ib = output.indices[i*3 + 1], ic = output.indices[i*3 + 2];
                    const vertex &a = output.vertices[ia], &b = output.vertices[ib], &c = output.vertices[ic];
                    vec ab = vec(b.position).sub(a.position), ac = vec(c.position).sub(a.position), normal;
                    normal.cross(ab, ac);
                    normals[ia].add(normal);
                    normals[ib].add(normal);
                    normals[ic].add(normal);
                }
                wrapnormals(source, normals);
                for(size_t i = 0; i < output.vertices.size(); ++i)
                    output.vertices[i].normal = normals[i].squaredlen() > 1e-20f ? normals[i].normalize() : vec(0, 0, 1);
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

            static options currentoptions(const Slot *slot = NULL)
            {
                int divisor = 1 << (maxmeshquality - hmmquality);
                float threshold = slot ? slot->hmmthreshold : Slot::defaulthmmthreshold;
                options result;
                // The error threshold also reduces refinement on sources that stop before the triangle cap.
                result.maxerror = min(threshold*hmmglobalthreshold*divisor, 1.0f);
                result.maxtriangles = hmmmaxtris/divisor;
                result.displacementscale = (slot ? slot->hmmscale : Slot::defaulthmmscale)*hmmglobalscale;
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

            static constexpr uint hmmcacheversion = 3, samplingversion = 3;
            static constexpr size_t hmmcacheheaderwords = 13;
            static constexpr size_t sourcecachelimit = 64 << 20, inputqueuelimit = 64 << 20;
            static constexpr uint maxsourcetriangles = 1 << 20;
            static constexpr uint64_t fnvoffset = 14695981039346656037ULL;

            struct sourceentry
            {
                sourceentry(uint64_t content, const std::string &key, const std::string &resource) : content(content), key(key), resource(resource) {}

                sourcemesh geometry;
                uint64_t content;
                std::string key, resource;
                uint lastuse = 0;
                int width = 0, height = 0, quality = 0, maxtriangles = 0;
                float threshold = 0;
                size_t diskbytes = 0;
                stopreason stoppedby = STOP_INVALID_INPUT;
                GLuint buffer = 0;
                GLenum indextype = GL_UNSIGNED_INT;
                size_t indexoffset = 0, gpubytes = 0;

                void releasegpu()
                {
                    if(buffer && SDL_GL_GetCurrentContext()) glDeleteBuffers_(1, &buffer);
                    buffer = 0;
                    gpubytes = 0;
                }

                ~sourceentry()
                {
                    releasegpu();
                }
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
                size_t hits = 0, memoryhits = 0, misses = 0, jobs = 0, peakprojection = 0;
                uint start = 0, loading = 0, generating = 0, elapsed = 0;
            };

            // The render thread owns resource lookup, cache indexing and file I/O.
            // Workers only fill their assigned source meshes while the queue is frozen.
            static std::map<std::string, std::shared_ptr<sourceentry>> sourcecache;
            static std::map<std::pair<std::string, float>, std::weak_ptr<sourceentry>> sourcesbyname;
            static std::set<std::string> failedsources;
            static std::unordered_map<const VSlot *, std::shared_ptr<sourceentry>> regionsources;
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

            static bool shaderonlyparallax(const float *parallax)
            {
                if(!parallax) return false;
                // Legacy world shaders can use offsets spanning many texture repeats for optical effects.
                // Keep those effects in the shader. HMM interprets the same offset as a physical height.
                return !finitefloat(parallax[0]) || !finitefloat(parallax[1]) ||
                       fabsf(parallax[1]) > 1.0f || fabsf(parallax[0] + parallax[1]) > 1.0f;
            }

            static bool displacementparams(const VSlot &vslot, float &scale, float &bias)
            {
                if(!::hmm || !vslot.slot || !vslot.slot->shader || !vslot.scroll.iszero()) return false;
                const Slot &slot = *vslot.slot;
                Texture *diffuse = diffusetexture(slot);
                if(slot.hmmscale <= 0 || depthtexture(slot) < 0 || !diffuse || diffuse == notexture) return false;
                const float *parallax = findmaterialparam(slot, vslot, "parallaxscale");
                if(!parallax || shaderonlyparallax(parallax)) return false;
                const float *tessscale = findmaterialparam(slot, vslot, "tessscale");
                float worldperuv = slot.hmmscale*vslot.scale*(diffuse->xs + diffuse->ys)/(2.0f*TEX_SCALE);
                if(tessscale) worldperuv *= max(tessscale[0], 0.0f);
                scale = parallax[0]*worldperuv;
                bias = parallax[1]*worldperuv;
                return finitefloat(scale) && finitefloat(bias);
            }

            static bool validheightmap(int width, int height)
            {
                return width > 0 && height > 0 && width <= maxheightmapdimension && height <= maxheightmapdimension;
            }

            static heightfield imagefield(const uchar *pixels, int width, int height, int pitch, int bpp)
            {
                heightfield field{ width, height, std::vector<float>(size_t(width)*height) };
                loop(y, height) loop(x, width) field.values[size_t(y)*width + x] = pixels[size_t(y)*pitch + x*bpp]/255.0f;
                return field;
            }

            static stopreason generatesource(const heightfield &field, const options &settings, sourcemesh &output,
                                             const std::atomic<bool> *canceled = NULL)
            {
                triangulator builder(field);
                stopreason result = builder.run(settings.maxerror, settings.maxtriangles, canceled);
                if(result == STOP_INVALID_INPUT) return result;
                output.remainingerror = min(builder.remainingerror(), 1.0f);
                const std::vector<point> &points = builder.getpoints();
                std::vector<uint> mapped(points.size(), UINT_MAX);
                builder.gettriangles(output.indices);
                output.minheight = 1.0f;
                output.maxheight = 0.0f;
                for(uint &index : output.indices)
                {
                    uint &vertexindex = mapped[index];
                    if(vertexindex == UINT_MAX)
                    {
                        const point &p = points[index];
                        vertexindex = uint(output.vertices.size());
                        auto &v = output.vertices.emplace_back();
                        v.setsample(p, field.width, field.height);
                        v.height = field.at(p);
                        output.minheight = min(output.minheight, v.height);
                        output.maxheight = max(output.maxheight, v.height);
                    }
                    index = vertexindex;
                }
                return result;
            }

            static std::string hmmcachefilename(std::string &resource, int quality, uint64_t settingshash)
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
                static const char *const qualitysuffix[] = { ".sixteenth", ".eighth", ".quarter", ".half", ".high" };
                defformatstring(suffix, "%s.%08x%08x.acm", qualitysuffix[quality], uint(settingshash >> 32), uint(settingshash));
                return filename + suffix;
            }

            static bool hmmcachedata(FILE *file, uint *words, size_t count, bool writing, uLong *checksum = NULL)
            {
                if(writing) for(size_t i = 0; i < count; ++i) words[i] = lilswap(words[i]);
                size_t transferred = writing ? fwrite(words, sizeof(uint), count, file) : fread(words, sizeof(uint), count, file);
                if(transferred != count) return false;
                if(checksum) *checksum = crc32(*checksum, reinterpret_cast<const Bytef *>(words), uInt(count*sizeof(uint)));
                if(!writing) for(size_t i = 0; i < count; ++i) words[i] = lilswap(words[i]);
                return true;
            }

            static size_t hmmcachefilesize(size_t vertices, size_t indices)
            {
                return (hmmcacheheaderwords + 3*vertices + indices)*sizeof(uint);
            }

            static bool hmmcachepayload(FILE *file, sourcemesh &geometry, bool writing, uLong &checksum)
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
                    if(!hmmcachedata(file, words, 3, writing, &checksum)) return false;
                    if(writing) continue;
                    if(words[2] > 0x3F800000U) return false;
                    memcpy(&vertex.uv.x, words, sizeof(float));
                    memcpy(&vertex.uv.y, words + 1, sizeof(float));
                    memcpy(&vertex.height, words + 2, sizeof(float));
                }
                for(uint &index : geometry.indices)
                {
                    uint word = writing ? index : 0;
                    if(!hmmcachedata(file, &word, 1, writing, &checksum)) return false;
                    if(!writing) index = word;
                }
                return true;
            }

            static bool validhmmcache(sourcemesh &geometry, int width, int height)
            {
                std::vector<point> points;
                points.reserve(geometry.vertices.size());
                std::map<point, float> heights;
                geometry.minheight = geometry.maxheight = geometry.vertices[0].height;
                for(sourcemesh::vertex &vertex : geometry.vertices)
                {
                    vec2 uv = vertex.uv;
                    if(!finitefloat(uv.x) || !finitefloat(uv.y) || uv.x <= -1 || uv.x >= 2 || uv.y <= -1 || uv.y >= 2) return false;
                    point p(int(floorf(uv.x*width)), int(floorf(uv.y*height)));
                    vertex.setsample(p, width, height);
                    if(uv.squaredist(vertex.uv) > 1e-12f) return false;
                    point wrapped(heightfield::wrap(p.x, width), heightfield::wrap(p.y, height));
                    if(heights.emplace(wrapped, vertex.height).first->second != vertex.height) return false;
                    geometry.minheight = min(geometry.minheight, vertex.height);
                    geometry.maxheight = max(geometry.maxheight, vertex.height);
                    points.push_back(p);
                }
                if(heights.size()*6 != geometry.indices.size()) return false;
                // Canonicalize the endpoints together so every edge has a partner, including edges between repeats.
                std::vector<std::tuple<int, int, int, int, bool>> edges;
                edges.reserve(geometry.indices.size());
                int64_t totalarea = 0;
                for(size_t i = 0; i < geometry.indices.size(); i += 3)
                {
                    uint a = geometry.indices[i], b = geometry.indices[i + 1], c = geometry.indices[i + 2];
                    if(a >= points.size() || b >= points.size() || c >= points.size()) return false;
                    const point &p = points[a], &q = points[b], &r = points[c];
                    int area = edge(p, q, r);
                    if(area <= 0 || !ownscircumcenter(p, q, r, width, height)) return false;
                    totalarea += area;
                    const point *corners[] = { &p, &q, &r };
                    loopk(3)
                    {
                        const point &from = *corners[k], &to = *corners[(k + 1)%3];
                        bool forward = from < to;
                        const point &lo = forward ? from : to, &hi = forward ? to : from;
                        edges.emplace_back(heightfield::wrap(lo.x, width), heightfield::wrap(lo.y, height), hi.x - lo.x, hi.y - lo.y, forward);
                    }
                }
                if(totalarea != 2*int64_t(width)*height) return false;
                std::sort(edges.begin(), edges.end());
                for(size_t i = 0; i < edges.size(); i += 2)
                {
                    auto opposite = edges[i];
                    if(std::get<4>(opposite)) return false;
                    std::get<4>(opposite) = true;
                    if(opposite != edges[i + 1]) return false;
                }
                return true;
            }

            static uint64_t wordpair(uint low, uint high)
            {
                return uint64_t(low) | (uint64_t(high) << 32);
            }

            static bool loadhmmcache(const sourceinput &input)
            {
                if(input.filename.empty()) return false;
                FILE *file = fopen(input.filename.c_str(), "rb");
                if(!file) return false;
                uint header[hmmcacheheaderwords];
                uLong checksum = 0;
                bool valid = hmmcachedata(file, header, hmmcacheheaderwords - 1, false, &checksum) &&
                             hmmcachedata(file, header + hmmcacheheaderwords - 1, 1, false) && header[0] == 0x314D4341U &&
                             header[1] == hmmcacheversion &&
                             wordpair(header[2], header[3]) == input.content && wordpair(header[4], header[5]) == input.settingshash &&
                             header[6] == uint(input.width) && header[7] == uint(input.height) &&
                             header[8] >= 4 && header[8] <= uint(input.width*input.height)*9 &&
                             header[9] >= 6 && header[9] <= uint(input.settings.maxtriangles)*3 && header[9]%3 == 0 &&
                             header[8] <= header[9] && header[10] <= STOP_EXACT && header[11] <= floatbits(1.0f);
                sourcemesh geometry;
                size_t bytes = 0;
                if(valid)
                {
                    bytes = hmmcachefilesize(header[8], header[9]);
                    valid = fseek(file, 0, SEEK_END) == 0 && ftell(file) == long(bytes) && fseek(file, sizeof(header), SEEK_SET) == 0;
                }
                if(valid)
                {
                    geometry.vertices.resize(header[8]);
                    geometry.indices.resize(header[9]);
                    valid = hmmcachepayload(file, geometry, false, checksum) && checksum == header[12] &&
                            validhmmcache(geometry, input.width, input.height);
                    memcpy(&geometry.remainingerror, header + 11, sizeof(float));
                }
                fclose(file);
                if(!valid) return false;
                input.entry->geometry = std::move(geometry);
                input.entry->stoppedby = stopreason(header[10]);
                input.entry->diskbytes = bytes;
                return true;
            }

            static size_t savehmmcache(const sourceinput &input)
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
                uint header[] = { 0x314D4341U, hmmcacheversion, uint(input.content), uint(input.content >> 32), uint(input.settingshash),
                                  uint(input.settingshash >> 32), uint(input.width), uint(input.height), uint(geometry.vertices.size()),
                                  uint(geometry.indices.size()), uint(input.entry->stoppedby), floatbits(geometry.remainingerror), 0 };
                bool written = false;
                if(file)
                {
                    uLong checksum = 0;
                    written = hmmcachedata(file, header, hmmcacheheaderwords - 1, true, &checksum) &&
                              hmmcachedata(file, header + hmmcacheheaderwords - 1, 1, true) && hmmcachepayload(file, geometry, true, checksum) &&
                              fseek(file, (hmmcacheheaderwords - 1)*sizeof(uint), SEEK_SET) == 0;
                    uint word = uint(checksum);
                    written = written && hmmcachedata(file, &word, 1, true);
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
                return written ? hmmcachefilesize(geometry.vertices.size(), geometry.indices.size()) : 0;
            }
            static void prunehmmcache()
            {
                size_t memory = 0;
                std::vector<decltype(sourcecache)::iterator> evictable;
                for(auto entry = sourcecache.begin(); entry != sourcecache.end(); ++entry)
                {
                    memory += entry->second->geometry.memoryusage() + entry->second->gpubytes;
                    if(entry->second.use_count() == 1) evictable.push_back(entry);
                }
                if(memory <= sourcecachelimit) return;
                std::sort(evictable.begin(), evictable.end(), [](auto a, auto b) { return a->second->lastuse < b->second->lastuse; });
                for(auto entry : evictable)
                {
                    if(memory <= sourcecachelimit) break;
                    memory -= entry->second->geometry.memoryusage() + entry->second->gpubytes;
                    sourcecache.erase(entry);
                }
            }

            static void reporthmmstatistics()
            {
                size_t meshes = 0, vertices = 0, triangles = 0, sourcebytes = 0, diskbytes = 0;
                size_t sourcegpu = 0, allocations = 0, complete = 0, partial = 0, instancegpu = 0, groupram = 0;
                size_t boundarytriangles = 0, boundarygpu = 0, descriptorram = 0;
                size_t seams = 0, corrected = 0, inserted = 0, extra = 0;
                uint64_t generation = 0;
                std::set<const sourceentry *> entries;
                for(const auto &entry : sourcecache)
                    entries.insert(entry.second.get());
                for(const auto &file : buildstats.files) diskbytes += file.second;
                for(const auto &region : regioncaches)
                {
                    const regioncache &cache = region.second;
                    seams += cache.seamcount;
                    corrected += cache.correctedvertices;
                    inserted += cache.insertedvertices;
                    extra += cache.seamtriangles;
                    complete += cache.instancecount;
                    partial += cache.partialtiles;
                    instancegpu += cache.instancecount*sizeof(instance);
                    boundarytriangles += cache.boundaryindices/3;
                    boundarygpu += cache.gpumemory - cache.instancecount*sizeof(instance);
                    generation += cache.generationticks;
                    descriptorram += cache.batches.capacity()*sizeof(surfacebatch) +
                                     (cache.authored.capacity() + cache.draws.capacity())*sizeof(elementset);
                    for(const surfacebatch &batch : cache.batches) descriptorram += batch.edges.capacity()*sizeof(ushort);
                    for(const cachedelement &element : cache.elements)
                    {
                        if(element.source) entries.insert(element.source.get());
                        groupram += element.groups.capacity()*sizeof(instancegroup);
                        descriptorram += element.boundarygroups.capacity()*sizeof(scaledbounds);
                    }
                }
                for(const sourceentry *entry : entries)
                {
                    if(entry->geometry.indices.empty()) continue;
                    ++meshes;
                    vertices += entry->geometry.vertices.size();
                    triangles += entry->geometry.indices.size()/3;
                    sourcebytes += entry->geometry.memoryusage();
                    sourcegpu += entry->gpubytes;
                    if(entry->buffer) ++allocations;
                }
                conoutf(CON_INFO, "HMM cache: %u heightmaps, %u mesh keys, %u hits, %u misses, %u generation jobs",
                        uint(buildstats.heightmaps.size()), uint(buildstats.files.size()), uint(buildstats.hits), uint(buildstats.misses),
                        uint(buildstats.jobs));
                conoutf(CON_INFO, "HMM cache hits: %u resident, %u disk", uint(buildstats.memoryhits),
                        uint(buildstats.hits - buildstats.memoryhits));
                conoutf(CON_INFO, "HMM cache: %u resident meshes, %u GPU allocations, %u vertices and %u stored source triangles, "
                        "%.3f MiB source RAM, %.3f MiB source VRAM, %.3f MiB disk",
                        uint(meshes), uint(allocations), uint(vertices), uint(triangles), sourcebytes/1048576.0,
                        sourcegpu/1048576.0, diskbytes/1048576.0);
                conoutf(CON_INFO, "HMM tiles: %u instances for complete tiles, %u partial tiles, "
                        "%.3f MiB instance buffers, %.3f MiB group RAM, %.3f ms placement and boundary generation",
                        uint(complete), uint(partial), instancegpu/1048576.0, groupram/1048576.0, 1000.0*generation/SDL_GetPerformanceFrequency());
                conoutf(CON_INFO, "HMM boundary: %u stored triangles, %.3f MiB additional VRAM, "
                        "%.3f MiB descriptor RAM, %.3f MiB peak projection memory",
                        uint(boundarytriangles), boundarygpu/1048576.0, descriptorram/1048576.0,
                        buildstats.peakprojection/1048576.0);
                conoutf(CON_INFO, "HMM seams: %u classified for correction, %u corrected vertices, "
                        "%u inserted vertices, %u refinement triangles", uint(seams), uint(corrected), uint(inserted), uint(extra));
                conoutf(CON_INFO, "HMM streaming: %u regions ready, %u jobs preparing, %.0f source triangles visited in %.0f jobs",
                        uint(resident.size()), uint(preparing.size()), double(streamedtriangles), double(streamedjobs));
                conoutf(CON_INFO, "HMM cache: %u ms loading, %u ms generation, %u ms total build", buildstats.loading, buildstats.generating,
                        buildstats.elapsed);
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
                        if(!work.canceled) input.entry->geometry.builduvindex();
                        ++work.processed;
                    }
                    return 0;
                }
            };

            static void generateheightmaps()
            {
                if(sourceinputs.empty()) return;
                geometryprofile::timer profile(geometryprofile::HMM_WORKERS, sourceinputs.size());
                uint started = SDL_GetTicks();
                int count = min(max(hmmthreads ? hmmthreads : numcpus, 1), int(sourceinputs.size()));
                size_t maxscratch = 1;
                for(const sourceinput &input : sourceinputs)
                {
                    size_t samples = input.samples.size(), sites = min(samples, size_t(input.settings.maxtriangles/2));
                    // Account for the nine planar copies and spare capacity in the triangulator's vectors.
                    maxscratch = max(maxscratch, 16*samples + 2048*sites);
                }
                count = min(count, int(max(size_t(1), (size_t(256) << 20)/maxscratch)));
                hmmworker work;
                if(count <= 1) hmmworker::run(&work);
                else
                {
                    std::vector<SDL_Thread *> threads;
                    loopi(count) if(SDL_Thread *thread = SDL_CreateThread(hmmworker::run, "HMM bake", &work)) threads.push_back(thread);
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
                    geometryprofile::timer wait(geometryprofile::HMM_WAIT, threads.size());
                    for(SDL_Thread *thread : threads) SDL_WaitThread(thread, NULL);
                }
                buildstats.jobs += work.processed;
                buildstats.generating += SDL_GetTicks() - started;

                for(sourceinput &input : sourceinputs)
                {
                    if(!input.entry->geometry.indices.empty())
                    {
                        input.entry->diskbytes = savehmmcache(input);
                        if(!input.entry->diskbytes && !input.filename.empty() && hmmdebug)
                            conoutf(CON_WARN, "HMM cache: could not save %s", input.filename.c_str());
                        buildstats.files[input.keyname] = input.entry->diskbytes;
                    }
                    else if(bakecanceled) sourcecache.erase(input.keyname);
                    else conoutf(CON_WARN, "HMM cache: refinement failed for %s (%dx%d, budget %d)", input.entry->resource.c_str(),
                                 input.width, input.height, input.settings.maxtriangles);
                }
                sourceinputs.clear();
                queuedbytes = 0;
            }

            static bool validheightmap(const ImageData &image)
            {
                return image.data && !image.compressed && validheightmap(image.w, image.h) && image.bpp > 0;
            }

            static bool prepareheightmap(ImageData &image)
            {
                if(!validheightmap(image)) return false;
                int extent = max(image.w, image.h);
                if(extent > hmmmaxtexsize)
                {
                    int width = max((image.w*hmmmaxtexsize + extent/2)/extent, 1);
                    int height = max((image.h*hmmmaxtexsize + extent/2)/extent, 1);
                    scaleimage(image, width, height);
                }
                return true;
            }

            static std::shared_ptr<sourceentry> resolvesourcemesh(const std::string &name, const ImageData &image, const options &settings)
            {
                size_t separator = !name.empty() && name[0] == '<' ? name.find_last_of('>') + 1 : 0;
                std::string resource = name.substr(separator);
                int quality = hmmquality;
                uint64_t settingshash = hashword(fnvoffset, samplingversion);
                settingshash = hashword(settingshash, hmmcacheversion);
                settingshash = hashword(settingshash, floatbits(settings.maxerror));
                settingshash = hashword(settingshash, uint(settings.maxtriangles));
                settingshash = hashword(settingshash, uint(hmmmaxtris));
                settingshash = hashword(settingshash, uint(quality));
                settingshash = hashword(settingshash, uint(hmmmaxtexsize));
                settingshash = hashbytes(settingshash, name.data(), separator);
                std::string filename = hmmcachefilename(resource, quality, settingshash);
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
                    ++buildstats.memoryhits;
                }
                else
                {
                    if(found != sourcecache.end()) found->second->releasegpu();
                    entry = std::make_shared<sourceentry>(content, filename, resource);
                    entry->width = image.w;
                    entry->height = image.h;
                    entry->quality = quality;
                    entry->maxtriangles = settings.maxtriangles;
                    entry->threshold = settings.maxerror;
                    sourcecache[filename] = entry;
                    sourceinput input{ entry, filename, resolved, content, settingshash, image.w, image.h, settings, {} };
                    if(settings.maxtriangles < 2)
                    {
                        conoutf(CON_WARN, "HMM cache: %s needs two triangles for its periodic base tile (budget %d)",
                                 resource.c_str(), settings.maxtriangles);
                    }
                    else if(loadhmmcache(input))
                    {
                        entry->geometry.builduvindex();
                        ++buildstats.hits;
                    }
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
                sourcesbyname[{ name, settings.maxerror }] = entry;
                buildstats.loading += SDL_GetTicks() - started;
                return entry;
            }

            static std::shared_ptr<sourceentry> preparesourcemesh(const Slot &slot, const Slot::Tex &tex)
            {
                std::string name = materialfilename(slot, tex);
                if(failedsources.count(name)) return NULL;
                options settings = currentoptions(&slot);
                auto alias = sourcesbyname.find({ name, settings.maxerror });
                if(alias != sourcesbyname.end())
                {
                    if(auto entry = alias->second.lock())
                    {
                        entry->lastuse = ++sourceclock;
                        ++buildstats.hits;
                        ++buildstats.memoryhits;
                        buildstats.files[entry->key] = entry->diskbytes;
                        buildstats.heightmaps.insert(entry->resource);
                        return entry;
                    }
                }

                uint started = SDL_GetTicks();
                ImageData image;
                bool loaded = loadtexturedata(slot, tex, image, false);
                buildstats.loading += SDL_GetTicks() - started;
                if(!loaded || !prepareheightmap(image))
                {
                    failedsources.insert(name);
                    return NULL;
                }
                auto entry = resolvesourcemesh(name, image, settings);
                image.cleanup();
                if(queuedbytes >= inputqueuelimit) generateheightmaps();
                return entry;
            }

            static void preparevslot(const VSlot &vslot)
            {
                if(bakecanceled || regionsources.count(&vslot)) return;
                std::shared_ptr<sourceentry> entry;
                float scale, bias;
                if(displacementparams(vslot, scale, bias))
                {
                    const Slot &slot = *vslot.slot;
                    const Slot::Tex &tex = slot.sts[depthtexture(slot)];
                    entry = preparesourcemesh(slot, tex);
                }
                regionsources.emplace(&vslot, std::move(entry));
            }

            static const VSlot *projectionvslot(const VSlot &vslot, const VSlot *other, int layermask)
            {
                // Both draws of a blended surface must share the same geometry.
                if(other && (shaderonlyparallax(findmaterialparam(*vslot.slot, vslot, "parallaxscale")) ||
                             shaderonlyparallax(findmaterialparam(*other->slot, *other, "parallaxscale")))) return NULL;
                const VSlot *base, *layer;
                materiallayers(vslot, other, layermask, base, layer);
                const VSlot *candidates[] = { base, layer };
                for(const VSlot *candidate : candidates)
                {
                    if(!candidate) continue;
                    auto found = regionsources.find(candidate);
                    if(found != regionsources.end() && found->second && !found->second->geometry.indices.empty()) return candidate;
                }
                return NULL;
            }
            struct clipvertex
            {
                vec2 uv;
                float height;
                uint source;
                uchar edges, sourceedges;

                clipvertex(const vec2 &uv, float height, uint source = UINT_MAX, uchar edges = 0, uchar sourceedges = 0)
                    : uv(uv), height(height), source(source), edges(edges), sourceedges(sourceedges) {}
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

                bool operator==(const projectedkey &other) const
                {
                    loopk(3) if(position[k] != other.position[k] || normal[k] != other.normal[k]) return false;
                    return uv[0] == other.uv[0] && uv[1] == other.uv[1];
                }
            };

            struct projectedhash
            {
                size_t operator()(const projectedkey &key) const
                {
                    uint64_t hash = fnvoffset;
                    loopk(3)
                    {
                        hash = (hash ^ uint64_t(key.position[k]))*1099511628211ULL;
                        hash = (hash ^ uint64_t(key.normal[k]))*1099511628211ULL;
                    }
                    loopk(2) hash = (hash ^ uint64_t(key.uv[k]))*1099511628211ULL;
                    return size_t(hash ^ (hash >> 32));
                }
            };

            static double uvarea(const vec2 &a, const vec2 &b, const vec2 &c)
            {
                return (double(b.x) - a.x)*(double(c.y) - a.y) - (double(b.y) - a.y)*(double(c.x) - a.x);
            }

            static void clipedge(std::vector<clipvertex> &polygon, std::vector<clipvertex> &output, const vec2 &a, const vec2 &b, float winding,
                                 uchar edge, const clipvertex *sourcetriangle)
            {
                output.clear();
                clipvertex previous = polygon.back();
                double previousside = uvarea(a, b, previous.uv)*winding;
                for(clipvertex current : polygon)
                {
                    double currentside = uvarea(a, b, current.uv)*winding;
                    if((previousside < 0 && currentside > 0) || (previousside > 0 && currentside < 0))
                    {
                        uchar shared = previous.sourceedges & current.sourceedges;
                        const clipvertex *start = &previous, *end = &current;
                        double ds = previousside, de = currentside;
                        // Recover the original source mesh segment even when an earlier plane shortened it.
                        loopk(3) if(shared & (1 << k))
                        {
                            start = &sourcetriangle[k];
                            end = &sourcetriangle[(k + 1)%3];
                            ds = uvarea(a, b, start->uv)*winding;
                            de = uvarea(a, b, end->uv)*winding;
                            if(ds == de)
                            {
                                start = &previous;
                                end = &current;
                                ds = previousside;
                                de = currentside;
                            }
                            break;
                        }
                        if(end->uv.x < start->uv.x || (end->uv.x == start->uv.x && end->uv.y < start->uv.y))
                        {
                            swap(start, end);
                            swap(ds, de);
                        }
                        double t = clamp(ds/(ds - de), 0.0, 1.0);
                        vec2 uv(float(start->uv.x + (double(end->uv.x) - start->uv.x)*t),
                                float(start->uv.y + (double(end->uv.y) - start->uv.y)*t));
                        output.emplace_back(uv, float(start->height + (double(end->height) - start->height)*t), UINT_MAX,
                                            (previous.edges & current.edges) | edge, shared);
                    }
                    if(currentside >= 0)
                    {
                        if(currentside == 0) current.edges |= edge;
                        output.push_back(current);
                    }
                    previous = current;
                    previousside = currentside;
                }
                polygon.swap(output);
            }

            static void queryuvindex(const sourcemesh &geometry, uint index, const vec2 *uv, float winding, std::vector<uint> &triangles)
            {
                const sourcemesh::uvnode &node = geometry.uvnodes[index];
                const vec2 &lo = node.lo, &hi = node.hi;
                bool contained = true;
                loopk(3)
                {
                    const vec2 &a = uv[k], &b = uv[(k + 1)%3];
                    bool positivex = -(b.y - a.y)*winding >= 0, positivey = (b.x - a.x)*winding >= 0;
                    if(uvarea(a, b, vec2(positivex ? hi.x : lo.x, positivey ? hi.y : lo.y))*winding < 0) return;
                    contained &= uvarea(a, b, vec2(positivex ? lo.x : hi.x, positivey ? lo.y : hi.y))*winding > 0;
                }
                if(contained)
                {
                    // Store the containment flag in the low bit so sorting preserves source triangle order.
                    for(uint i = node.first; i < node.first + node.count; ++i)
                        triangles.push_back((geometry.uvtriangles[i] << 1) | 1);
                    return;
                }
                if(!node.right)
                {
                    for(uint i = node.first; i < node.first + node.count; ++i)
                    {
                        uint index = geometry.uvtriangles[i];
                        vec2 points[3];
                        loopk(3) points[k] = geometry.vertices[geometry.indices[index*3 + k]].uv;
                        uint flags = 0;
                        loopk(3)
                        {
                            const vec2 &a = uv[k], &b = uv[(k + 1)%3];
                            uint inside = 0, strict = 0;
                            loopj(3)
                            {
                                double side = uvarea(a, b, points[j])*winding;
                                inside += side >= 0;
                                strict += side > 0;
                            }
                            if(!inside) break;
                            flags |= 1 << k;
                            if(strict == 3) flags |= 1 << (k + 3);
                        }
                        if((flags&7) == 7) triangles.push_back((index << 1) | uint(flags == 63));
                    }
                    return;
                }
                queryuvindex(geometry, index + 1, uv, winding, triangles);
                queryuvindex(geometry, node.right, uv, winding, triangles);
            }

            static const std::vector<uint> &clippingcandidates(const std::shared_ptr<sourceentry> &source, const vec2 *uv, float winding,
                                                               std::vector<uint> &scratch)
            {
                struct configuration
                {
                    std::weak_ptr<sourceentry> source;
                    vec2 uv[3];
                    std::vector<uint> triangles;
                };
                static thread_local configuration cache[32];
                uint64_t hash = fnvoffset;
                loopk(3) hash = hashword(hashword(hash, floatbits(uv[k].x)), floatbits(uv[k].y));
                configuration &saved = cache[hash % (sizeof(cache)/sizeof(cache[0]))];
                if(saved.source.lock() == source && saved.uv[0] == uv[0] && saved.uv[1] == uv[1] && saved.uv[2] == uv[2])
                    return saved.triangles;

                const sourcemesh &geometry = source->geometry;
                scratch.clear();
                if(geometry.uvnodes.empty())
                {
                    for(uint i = 0; i < geometry.indices.size()/3; ++i) scratch.push_back(i << 1);
                    return scratch;
                }
                queryuvindex(geometry, 0, uv, winding, scratch);
                std::sort(scratch.begin(), scratch.end());
                if(scratch.size() <= 4096)
                {
                    saved.source = source;
                    loopk(3) saved.uv[k] = uv[k];
                    saved.triangles = scratch;
                }
                return scratch;
            }

            static vec decodednormal(const bvec4 &normal)
            {
                return bvec(normal).tonormal();
            }

            static vec barycentric(const vec2 &point, const vec2 *triangle, double area)
            {
                return vec(float(uvarea(triangle[1], triangle[2], point)/area), float(uvarea(triangle[2], triangle[0], point)/area),
                           float(uvarea(triangle[0], triangle[1], point)/area));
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

            static constexpr ushort seamedges = 7, invalidprojection = 1 << 6;
            static constexpr int boundarypolicyshift = 7;

            static void displacementtexgen(const VSlot &vslot, int dim, vec4 &sgen, vec4 &tgen)
            {
                if(!(vslot.slot->shader->type&SHADER_TRIPLANAR))
                {
                    calctexgen(vslot, dim, sgen, tgen);
                    return;
                }
                // Select the authored face axis in the triplanar shader's projection.
                Texture *texture = vslot.slot->sts[0].t;
                float scale = TEX_SCALE/vslot.scale;
                sgen = tgen = vec4(0, 0, 0, 0);
                sgen[dim == 0 ? 1 : 0] = scale/texture->xs;
                tgen[dim == 2 ? 1 : 2] = (dim == 2 ? scale : -scale)/texture->ys;
            }

            static void triangleuv(const surfacebatch &batch, const ::vertex *const *source, vec2 *uv)
            {
                int dim = clamp(int(source[0]->tc.z), 0, 2);
                loopk(3) uv[k] = batch.authoredprojection ? vec2(source[k]->tc.x, source[k]->tc.y) : batch.uv(source[k]->pos, dim);
            }

            static bool invertibleuv(const vec2 *uv)
            {
                loopk(3) if(!finitefloat(uv[k].x) || !finitefloat(uv[k].y) || fabsf(uv[k].x) > (1 << 20) || fabsf(uv[k].y) > (1 << 20))
                    return false;
                float span = max(uv[0].squaredist(uv[1]), max(uv[1].squaredist(uv[2]), uv[2].squaredist(uv[0])));
                return fabs(uvarea(uv[0], uv[1], uv[2])) > max(1e-10, double(span)*1e-7);
            }

            struct tilesurface
            {
                vec2 uv[3], tilebase;
                vec origin, tangent, bitangent, normal;
                float winding;
            };

            static vec tileposition(const tilesurface &surface, const vec2 &uv)
            {
                return vec(surface.origin).add(vec(surface.tangent).mul(uv.x)).add(vec(surface.bitangent).mul(uv.y));
            }

            enum tilecoverage { TILE_OUTSIDE, TILE_PARTIAL, TILE_INTERIOR };

            static tilecoverage classifytile(const vec2 *uv, float winding, const sourcemesh::uvnode &bounds)
            {
                loopk(2)
                {
                    if(max(uv[0][k], max(uv[1][k], uv[2][k])) <= bounds.lo[k] ||
                       min(uv[0][k], min(uv[1][k], uv[2][k])) >= bounds.hi[k]) return TILE_OUTSIDE;
                }
                bool interior = true;
                loopk(3)
                {
                    // A signed edge reaches its extrema at opposite corners of the mesh bounds.
                    const vec2 &a = uv[k], &b = uv[(k + 1)%3];
                    bool positivex = -(b.y - a.y)*winding >= 0, positivey = (b.x - a.x)*winding >= 0;
                    vec2 closest(positivex ? bounds.lo.x : bounds.hi.x, positivey ? bounds.lo.y : bounds.hi.y);
                    vec2 furthest(positivex ? bounds.hi.x : bounds.lo.x, positivey ? bounds.hi.y : bounds.lo.y);
                    if(uvarea(a, b, furthest)*winding <= 0) return TILE_OUTSIDE;
                    interior &= uvarea(a, b, closest)*winding > 0;
                }
                return interior ? TILE_INTERIOR : TILE_PARTIAL;
            }

            static void addinstance(instancebuckets &buckets, const tilesurface &surface, const vec2 &tile, const sourcemesh &mesh,
                                    const vec2 &meshcenter, const vec &radius, float scale, float bias)
            {
                vec2 relative = vec2(tile).sub(surface.tilebase);
                vec center = tileposition(surface, vec2(relative).add(meshcenter));
                vec lo = vec(center).sub(radius), hi = vec(center).add(radius);
                vec d0 = vec(surface.normal).mul(mesh.minheight*scale + bias), d1 = vec(surface.normal).mul(mesh.maxheight*scale + bias);
                vec offsetmin = vec(d0).min(d1).min(vec(0, 0, 0)), offsetmax = vec(d0).max(d1).max(vec(0, 0, 0));

                // Keep camera-distance selection local within the owning octree vertex array.
                static constexpr float groupwidth = 64.0f;
                auto &bucket = buckets[std::make_tuple(surface.winding > 0, int(floorf(center.x/groupwidth)), int(floorf(center.y/groupwidth)),
                                                       int(floorf(center.z/groupwidth)))];
                if(bucket.instances.empty()) bucket.bounds = { lo, hi, offsetmin, offsetmax };
                else
                {
                    bucket.bounds.bbmin.min(lo);
                    bucket.bounds.bbmax.max(hi);
                    bucket.bounds.offsetmin.min(offsetmin);
                    bucket.bounds.offsetmax.max(offsetmax);
                }
                const vec4 bitangent(surface.bitangent, tile.x), normal(surface.normal, tile.y);
                bucket.instances.push_back({ vec4(surface.origin, scale), vec4(surface.tangent, bias), bitangent, normal, relative });
            }

            struct seamtransition
            {
                float lengths[3], altitudes[3], width;
                uchar edges, corners;

                seamtransition(const ::vertex *const *source, const vec &normal, ushort flags, float width)
                    : width(width), edges(flags & seamedges), corners((flags >> 3) & seamedges)
                {
                    if(!edges && !corners) return;
                    float area = normal.magnitude();
                    loopk(3)
                    {
                        lengths[k] = source[(k + 1)%3]->pos.dist(source[(k + 2)%3]->pos);
                        altitudes[k] = area/lengths[k];
                    }
                }

                float ramp(float amount, float length) const
                {
                    if(amount <= 0) return 0;
                    if(width <= 0) return 1;
                    float t = clamp(amount*max(2.0f, length/width), 0.0f, 1.0f);
                    return t*t*(3 - 2*t);
                }

                float weight(const vec &weights) const
                {
                    float result = 1;
                    loopk(3)
                    {
                        int j = (k + 1)%3, l = (k + 2)%3;
                        float sum = weights[j] + weights[l];
                        if(sum <= 0)
                        {
                            if(corners & (1 << k)) return 0;
                            continue;
                        }
                        if((corners & (1 << k)) || (edges & (1 << j)))
                        {
                            float a = max(weights[j], 0.0f), b = max(weights[l], 0.0f);
                            float mix = a/(a + b);
                            float length = lengths[j] + (lengths[l] - lengths[j])*mix;
                            if(corners & (1 << k)) result = min(result, ramp(sum, length));
                            if(edges & (1 << j))
                            {
                                // Use perpendicular width in the strip and the same corner ramp along neighboring edges.
                                float span = length + (altitudes[k] - length)*(4*mix*(1 - mix));
                                result = min(result, ramp(weights[k], span));
                            }
                        }
                    }
                    return result;
                }
            };

            static void canonicaledge(const clipvertex &clipped, const vec2 *uv, const ::vertex *const *source, vec &weights, vec &position)
            {
                loopk(3) if(clipped.edges & (1 << k))
                {
                    int a = k, b = (k + 1)%3;
                    if(boundarypoint(source[b]->pos) < boundarypoint(source[a]->pos)) swap(a, b);
                    vec2 edge = vec2(uv[b]).sub(uv[a]);
                    int axis = fabsf(edge.x) >= fabsf(edge.y) ? 0 : 1;
                    float t = clamp(float((double(clipped.uv[axis]) - uv[a][axis])/(double(uv[b][axis]) - uv[a][axis])), 0.0f, 1.0f);
                    if(clipped.edges & (1 << ((k + 2)%3))) t = a == k ? 0 : 1;
                    if(clipped.edges & (1 << ((k + 1)%3))) t = a == k ? 1 : 0;
                    weights = vec(0, 0, 0);
                    weights[a] = 1 - t;
                    weights[b] = t;
                    position = t == 1 ? source[b]->pos : vec().lerp(source[a]->pos, source[b]->pos, t);
                    return;
                }
            }

            static bool previewmesh(const heightfield &field, const options &settings, const sourcemesh &source, stopreason stopped,
                                    uint start, mesh &output, statistics *stats)
            {
                output.clear();
                int width = field.width, height = field.height;
                output.width = width;
                output.height = height;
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
                generatenormals(source, output);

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

            static bool inspectheightmap(const char *filename, ImageData &image, const options &settings)
            {
                if(!prepareheightmap(image))
                {
                    conoutf(CON_ERROR, "HMM: unable to read heightmap %s", filename);
                    return false;
                }
                uint start = SDL_GetTicks();
                bool canceled = bakecanceled;
                bakecanceled = false;
                auto entry = resolvesourcemesh(filename, image, settings);
                generateheightmaps();
                bakecanceled = canceled;
                if(entry->geometry.indices.empty()) return false;

                int pitch = image.pitch > 0 ? image.pitch : image.w*image.bpp;
                heightfield field = imagefield(image.data, image.w, image.h, pitch, image.bpp);
                if(!previewmesh(field, settings, entry->geometry, entry->stoppedby, start, inspectedmesh, &inspectedstats)) return false;
                printstatistics(inspectedstats);
                prunehmmcache();
                return true;
            }

            static bool generatefile(const char *filename)
            {
                ImageData image;
                return loadtexturedata(filename, image) && inspectheightmap(filename, image, currentoptions());
            }

            static bool generatematerial(int vslotindex)
            {
                if(!::hmm)
                {
                    conoutf(CON_ERROR, "HMM: backend is disabled (set hmm 1)");
                    return false;
                }
                if(!vslots.inrange(vslotindex))
                {
                    conoutf(CON_ERROR, "HMM: invalid vslot %d", vslotindex);
                    return false;
                }
                VSlot &vslot = lookupvslot(vslotindex, true);
                if(!vslot.slot) return false;
                const Slot &slot = *vslot.slot;
                int depthindex = depthtexture(slot);
                if(depthindex < 0)
                {
                    conoutf(CON_ERROR, "HMM: vslot %d has no displacement heightmap", vslotindex);
                    return false;
                }
                const Slot::Tex &tex = slot.sts[depthindex];
                ImageData image;
                return loadtexturedata(slot, tex, image) && inspectheightmap(materialfilename(slot, tex).c_str(), image, currentoptions(&slot));
            }

            static void exportobj(const char *filename)
            {
                if(inspectedmesh.indices.empty())
                {
                    conoutf(CON_ERROR, "HMM: no inspected mesh to export");
                    return;
                }
                stream *file = openfile(filename, "w");
                if(!file)
                {
                    conoutf(CON_ERROR, "HMM: unable to open %s", filename);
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
                conoutf(CON_INFO, "HMM: exported %s", filename);
            }
        }

        options::options() : maxerror(Slot::defaulthmmthreshold), displacementscale(Slot::defaulthmmscale), maxtriangles(defaultmaxtris) {}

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
            if(width < 1 || height < 1 || indices.size()%3 || triangleerrors.size() != indices.size()/3) return false;
            if(!finitefloat(minheight) || !finitefloat(maxheight) || !finitefloat(mindisplacement) ||
               !finitefloat(maxdisplacement) || !finitefloat(maxerror) || !finitefloat(averageerror)) return false;
            for(size_t i = 0; i < vertices.size(); ++i)
            {
                const vertex &v = vertices[i];
                if(!finitefloat(v.position.x) || !finitefloat(v.position.y) || !finitefloat(v.position.z) ||
                   !finitefloat(v.normal.x) || !finitefloat(v.normal.y) || !finitefloat(v.normal.z) ||
                   !finitefloat(v.texcoord.x) || !finitefloat(v.texcoord.y) || !finitefloat(v.height) || !finitefloat(v.error) ||
                   v.texcoord.x <= -1 || v.texcoord.x >= 2 || v.texcoord.y <= -1 || v.texcoord.y >= 2 || v.error < 0) return false;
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
               !finitefloat(settings.maxerror) || !finitefloat(settings.displacementscale) || settings.maxerror < 0)
                return false;

            heightfield field{ width, height, std::vector<float>(size_t(width)*height) };
            loop(y, height) loop(x, width)
            {
                float sample = heights[size_t(y)*width + x];
                if(!finitefloat(sample)) return false;
                field.values[size_t(y)*width + x] = clamp(sample, 0.0f, 1.0f);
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
            return ::hmm != 0;
        }

        void beginbuild()
        {
            failedsources.clear();
            buildstats = cachestatistics();
            buildstats.start = SDL_GetTicks();
            builddisplacementmargin = 0;
            bakecanceled = false;
        }

        static void prepareworld()
        {
            geometryprofile::timer resources(geometryprofile::HMM_RESOURCES, surfaces.size(), !surfaces.empty());
            for(const surfaceregistration &surface : surfaces)
            {
                preparevslot(*surface.vslot);
                if(surface.layer) preparevslot(*surface.layer);
            }
            generateheightmaps();
        }

        static boundarypolicy classifyboundary(const boundaryinfo &edge)
        {
            // A region is uploaded and activated independently. Its exposed edges must also meet the authored mesh.
            if(edge.count == 1) return BOUNDARY_REGION;
            if(edge.hmmcount != edge.count) return BOUNDARY_VANILLA;
            if(edge.count != 2) return BOUNDARY_ATTENUATE;
            const boundaryincident &a = edge.incidents[0], &b = edge.incidents[1];
            if(a.reversed == b.reversed || a.source != b.source || a.scale != b.scale || a.bias != b.bias ||
               a.normal[0] != b.normal[0] || a.normal[1] != b.normal[1] || a.planenormal.dot(b.planenormal) < 0.5f)
                return BOUNDARY_ATTENUATE;

            // Preserve the authored angle correction when the shared direction is stable on both faces.
            loopk(2)
            {
                vec normal = decodednormal(a.normal[k]);
                if(normal.dot(a.planenormal) < 0.25f || normal.dot(b.planenormal) < 0.25f) return BOUNDARY_ATTENUATE;
            }
            loopk(2)
            {
                double phase = double(a.uv[0][k]) - b.uv[0][k];
                if(phase != round(phase) || phase != double(a.uv[1][k]) - b.uv[1][k]) return BOUNDARY_ATTENUATE;
            }
            return BOUNDARY_CONTINUOUS;
        }

        static void registerboundaries(regioncache &cache)
        {
            geometryprofile::timer edges(geometryprofile::HMM_EDGES);
            std::unordered_map<boundarykey, boundaryinfo, boundaryhash> boundaries;
            for(size_t i = 0; i < surfaces.size(); ++i)
            {
                const surfaceregistration &surface = surfaces[i];
                const vector<::vertex> &vertices = *surface.vertices;
                const vector<uint> &indices = *surface.indices;
                surfacebatch &batch = cache.batches[i];
                if(batch.source) batch.edges.resize(indices.length()/3);
                edges.items += indices.length()/3;
                for(int j = 0; j + 2 < indices.length(); j += 3)
                {
                    const ::vertex *source[] = { &vertices[indices[j]], &vertices[indices[j + 1]], &vertices[indices[j + 2]] };
                    vec normal;
                    normal.cross(vec(source[1]->pos).sub(source[0]->pos), vec(source[2]->pos).sub(source[0]->pos));
                    bool valid = normal.squaredlen() > 1e-20f;
                    vec2 uv[3];
                    bool hmmactive = false;
                    if(batch.source)
                    {
                        triangleuv(batch, source, uv);
                        hmmactive = valid && invertibleuv(uv);
                        if(!hmmactive) batch.edges[j/3] = invalidprojection;
                    }
                    if(!valid || (surface.layermask&LAYER_BOTTOM && surface.layer)) continue;
                    normal.normalize();
                    loopk(3)
                    {
                        int next = (k + 1)%3;
                        const vec &a = source[k]->pos, &b = source[next]->pos;
                        boundarykey key(a, b);
                        if(key.endpoints[0] == key.endpoints[1]) continue;
                        boundaryinfo &edge = boundaries[key];
                        if(hmmactive)
                        {
                            ++edge.hmmcount;
                            bool reversed = boundarypoint(b) < boundarypoint(a);
                            int first = reversed ? next : k, second = reversed ? k : next;
                            if(edge.count < 2)
                                edge.incidents[edge.count] = { &batch.source->geometry, { uv[first], uv[second] },
                                    { source[first]->norm, source[second]->norm }, normal, batch.scale, batch.bias, reversed };
                        }
                        ++edge.count;
                    }
                }
            }

            std::unordered_set<boundarypoint, boundaryhash> corners;
            for(auto &entry : boundaries)
            {
                boundaryinfo &edge = entry.second;
                if(!edge.hmmcount && edge.count != 1) continue;
                edge.policy = classifyboundary(edge);
                if(edge.policy == BOUNDARY_CONTINUOUS) continue;
                corners.insert(entry.first.endpoints[0]);
                corners.insert(entry.first.endpoints[1]);
                if(edge.hmmcount) ++cache.seamcount;
            }

            for(size_t i = 0; i < surfaces.size(); ++i)
            {
                surfacebatch &batch = cache.batches[i];
                if(!batch.source) continue;
                const vector<::vertex> &vertices = *surfaces[i].vertices;
                const vector<uint> &indices = *surfaces[i].indices;
                loopj(int(batch.edges.size()))
                {
                    ushort &flags = batch.edges[j];
                    if(flags & invalidprojection) continue;
                    loopk(3)
                    {
                        const vec &a = vertices[indices[j*3 + k]].pos, &b = vertices[indices[j*3 + (k + 1)%3]].pos;
                        auto edge = boundaries.find(boundarykey(a, b));
                        boundarypolicy policy = edge == boundaries.end() ? BOUNDARY_ATTENUATE : edge->second.policy;
                        flags |= ushort(policy) << (boundarypolicyshift + 2*k);
                        if(policy != BOUNDARY_CONTINUOUS) flags |= 1 << k;
                        if(corners.count(boundarypoint(a))) flags |= 1 << (k + 3);
                    }
                }
            }
        }

        static bool triangulate(const surfacebatch &batch, vector<::vertex> &vertices, vector<uint> &indices, regiongeometry &output,
                                size_t element, size_t &regionindices, const regionjob &job)
        {
            if(!batch.source || indices.empty()) return false;
            const std::atomic<bool> &canceled = job.canceled;
            float seamfade = job.seamfade;
            if(regionindices >= regionindexlimit) return false;
            size_t maxindices = regionindexlimit - regionindices;
            int originaltriangles = indices.length()/3;
            const sourcemesh &geometry = batch.source->geometry;
            float amplitudescale = batch.scale, amplitudebias = batch.bias;
            instancebuckets buckets;
            size_t instancecount = 0, partialtiles = 0;
            static constexpr size_t regioninstancelimit = 1 << 20;
            size_t existinginstances = output.instances.size();
            uint64_t remainingtiles = regioninstancelimit;
            std::vector<::vertex> projectedvertices;
            std::vector<uint> projectedindices;
            std::vector<uint> fallbackindices;
            std::unordered_map<projectedkey, uint, projectedhash> vertexmap;
            std::vector<clipvertex> polygon, scratch;
            std::vector<uint> queryscratch;
            std::vector<uint> polygonindices;
            struct cachedprojection
            {
                uint tile = 0, index;
            };
            std::vector<cachedprojection> tilevertices(geometry.vertices.size());
            uint tileid = 0;
            polygon.reserve(6);
            scratch.reserve(6);
            polygonindices.reserve(6);
            int sourceindices = indices.length();
            uint64_t remainingvisits = trianglevisitlimit;
            int appliedsources = 0;
            size_t correctedvertices = 0, insertedvertices = 0, seamtriangles = 0;

            for(int sourceindex = 0; sourceindex < originaltriangles; ++sourceindex)
            {
                if(canceled.load(std::memory_order_relaxed)) return false;
                int sourceoffset = sourceindex*3;
                ushort flags = batch.edges[sourceindex];
                if(flags & invalidprojection)
                {
                    loopk(3) fallbackindices.push_back(indices[sourceoffset + k]);
                    continue;
                }
                size_t remainingindices = sourceindices - sourceoffset - 3;
                size_t indexstart = projectedindices.size(), instancestart = instancecount;
                const ::vertex *source[3];
                loopk(3) source[k] = &vertices[indices[sourceoffset + k]];
                tilesurface surface;
                vec2 *uv = surface.uv;
                triangleuv(batch, source, uv);
                double area = uvarea(uv[0], uv[1], uv[2]);
                float winding = area < 0 ? -1.0f : 1.0f;
                vec ab = vec(source[1]->pos).sub(source[0]->pos), ac = vec(source[2]->pos).sub(source[0]->pos), normal;
                normal.cross(ab, ac);
                vec planenormal = vec(normal).normalize(), normals[3];
                loopk(3) normals[k] = decodednormal(source[k]->norm);
                bool constantnormal = source[0]->norm == source[1]->norm && source[0]->norm == source[2]->norm;
                vec direction = normals[0].squaredlen() > 1e-20f ? vec(normals[0]).normalize() : planenormal;
                surface.normal = direction;
                surface.winding = winding;
                vec2 duv = vec2(uv[1]).sub(uv[0]), dv = vec2(uv[2]).sub(uv[0]);
                surface.tangent = vec(ab).mul(dv.y).sub(vec(ac).mul(duv.y)).div(float(area));
                surface.bitangent = vec(ac).mul(duv.x).sub(vec(ab).mul(dv.x)).div(float(area));
                surface.tilebase = vec2(floorf(uv[0].x), floorf(uv[0].y));
                vec2 relativeuv[3];
                loopk(3) relativeuv[k] = vec2(uv[k]).sub(surface.tilebase);
                surface.origin = vec(source[0]->pos).sub(vec(surface.tangent).mul(relativeuv[0].x))
                    .sub(vec(surface.bitangent).mul(relativeuv[0].y));
                double relativearea = uvarea(relativeuv[0], relativeuv[1], relativeuv[2]);
                if(relativearea*winding <= 0) return false;
                seamtransition transition(source, normal, flags, seamfade);

                const sourcemesh::uvnode &bounds = geometry.uvnodes.front();
                vec2 meshcenter = vec2(bounds.lo).add(bounds.hi).mul(0.5f), halfsize = vec2(bounds.hi).sub(meshcenter);
                vec meshradius = vec(surface.tangent).abs().mul(halfsize.x).add(vec(surface.bitangent).abs().mul(halfsize.y));
                float seamreach = seamfade + halfsize.x*surface.tangent.magnitude() + halfsize.y*surface.bitangent.magnitude();
                vec2 uvmin = uv[0], uvmax = uv[0];
                loopk(2) { uvmin.min(uv[k + 1]); uvmax.max(uv[k + 1]); }
                int minx = int(ceil(double(uvmin.x) - bounds.hi.x)), maxx = int(floor(double(uvmax.x) - bounds.lo.x)),
                    miny = int(ceil(double(uvmin.y) - bounds.hi.y)), maxy = int(floor(double(uvmax.y) - bounds.lo.y));
                uint64_t tiles = uint64_t(maxx - minx + 1)*(maxy - miny + 1);
                if(tiles > remainingtiles) return false;
                remainingtiles -= tiles;

                for(int tiley = miny; tiley <= maxy; ++tiley) for(int tilex = minx; tilex <= maxx; ++tilex)
                {
                    if(canceled.load(std::memory_order_relaxed)) return false;
                    vec2 tile{ float(tilex), float(tiley) }, localuv[3];
                    loopk(3) localuv[k] = vec2(uv[k]).sub(tile);
                    tilecoverage coverage = classifytile(localuv, winding, bounds);
                    if(coverage == TILE_OUTSIDE) continue;

                    vec2 relativetile = vec2(tile).sub(surface.tilebase);
                    bool affected = false;
                    if(flags)
                    {
                        vec center = tileposition(surface, vec2(relativetile).add(meshcenter));
                        loopk(3)
                        {
                            const vec &a = source[k]->pos, &b = source[(k + 1)%3]->pos;
                            if(flags & (1 << k))
                            {
                                vec edge = vec(b).sub(a).normalize(), relative = vec(center).sub(a);
                                affected |= relative.project(edge).squaredlen() <= seamreach*seamreach;
                            }
                            if(flags & (1 << (k + 3))) affected |= center.squaredist(a) <= seamreach*seamreach;
                        }
                    }
                    // A full instance cannot straddle an authored edge. A clipped neighbor could insert
                    // a vertex at its intersection with the tile perimeter and evaluate distance fade there.
                    if(batch.instanceable && constantnormal && !affected && coverage == TILE_INTERIOR)
                    {
                        if(existinginstances + instancecount >= regioninstancelimit) return false;
                        addinstance(buckets, surface, tile, geometry, meshcenter, meshradius, amplitudescale, amplitudebias);
                        ++instancecount;
                        continue;
                    }

                    ++partialtiles;
                    geometryprofile::timer boundary(geometryprofile::HMM_BOUNDARY);
                    const auto &candidates = clippingcandidates(batch.source, localuv, winding, queryscratch);
                    if(remainingvisits < candidates.size()) return false;
                    remainingvisits -= candidates.size();
                    output.visitedtriangles += candidates.size();
                    ++tileid;
                    auto projectvertex = [&](const clipvertex &clipped, bool refinement = false) -> uint
                    {
                        cachedprojection *cached = clipped.source != UINT_MAX ? &tilevertices[clipped.source] : NULL;
                        if(cached && cached->tile == tileid) return cached->index;
                        const vec2 &sample = clipped.uv;
                        vec weights = barycentric(sample, relativeuv, relativearea);
                        ::vertex vertex;
                        vertex.basepos = tileposition(surface, sample);
                        if(clipped.edges) canonicaledge(clipped, relativeuv, source, weights, vertex.basepos);
                        vec displacementnormal = direction;
                        if(!constantnormal)
                        {
                            displacementnormal = vec(normals[0]).mul(weights.x).add(vec(normals[1]).mul(weights.y))
                                .add(vec(normals[2]).mul(weights.z));
                            if(displacementnormal.squaredlen() > 1e-20f) displacementnormal.normalize();
                            else displacementnormal = planenormal;
                        }
                        float weight = affected ? transition.weight(weights) : 1.0f;
                        float displacement = (clipped.height*amplitudescale + amplitudebias)*weight;
                        vertex.pos = vec(vertex.basepos).add(vec(displacementnormal).mul(displacement));
                        const vec &tc = source[0]->tc;
                        vertex.tc = vec(tc).add(vec(source[1]->tc).sub(tc).mul(weights.y)).add(vec(source[2]->tc).sub(tc).mul(weights.z));
                        // Authored vertices use Z for the projection axis. Mark projected vertices for the parallax fade.
                        vertex.tc.z = -1.0f;
                        if(batch.authoredprojection)
                        {
                            vertex.tc.x = surface.tilebase.x + sample.x;
                            vertex.tc.y = surface.tilebase.y + sample.y;
                        }
                        projectedkey key(vertex.basepos, displacementnormal, vec2(vertex.tc.x, vertex.tc.y));
                        auto found = vertexmap.find(key);
                        if(found != vertexmap.end() && projectedvertices[found->second].pos == vertex.pos &&
                           projectedvertices[found->second].basepos == vertex.basepos)
                        {
                            if(cached) *cached = { tileid, found->second };
                            return found->second;
                        }
                        if(size_t(vertices.length()) + projectedvertices.size() >= regionvertexlimit) return UINT_MAX;
                        vertex.norm = source[0]->norm;
                        vertex.tangent = source[0]->tangent;
                        uint index = uint(projectedvertices.size());
                        if(cached) *cached = { tileid, index };
                        projectedvertices.push_back(vertex);
                        if(found == vertexmap.end()) vertexmap.emplace(key, index);
                        bool corrected = weight < 1 || clipped.edges;
                        if(corrected) ++correctedvertices;
                        if(clipped.source == UINT_MAX) ++insertedvertices;
                        if(job.debugseams && (corrected || refinement) && output.debugvertices.size() < 2048)
                            output.debugvertices.emplace_back(uint(vertices.length()) + index, refinement);
                        return index;
                    };

                    auto emit = [&](uint a, uint b, uint c)
                    {
                        if(projectedindices.size() + fallbackindices.size() + 3 + remainingindices > maxindices) return false;
                        projectedindices.push_back(a);
                        projectedindices.push_back(b);
                        projectedindices.push_back(c);
                        return true;
                    };

                    for(uint candidate : candidates)
                    {
                        size_t meshindex = size_t(candidate >> 1)*3;
                        ++boundary.items;
                        bool sampled = (meshindex/3 + tilex + tiley) % 64 == 0;
                        polygon.clear();
                        {
                            geometryprofile::timer clipping(geometryprofile::HMM_CLIP, 1, sampled);
                            loopk(3)
                            {
                                uint index = geometry.indices[meshindex + k];
                                const sourcemesh::vertex &input = geometry.vertices[index];
                                vec2 uv = vec2(relativetile).add(input.repeat).add(input.phase);
                                polygon.emplace_back(uv, input.height, index, 0, (1 << k) | (1 << ((k + 2)%3)));
                            }
                            const clipvertex sourcetriangle[] = { polygon[0], polygon[1], polygon[2] };
                            if(!(candidate&1)) loopk(3)
                            {
                                clipedge(polygon, scratch, relativeuv[k], relativeuv[(k + 1)%3], winding, 1 << k, sourcetriangle);
                                if(polygon.size() < 3) break;
                            }
                        }
                        if(polygon.size() < 3) continue;

                        geometryprofile::timer projection(geometryprofile::HMM_PROJECT, polygon.size(), sampled);
                        polygonindices.clear();
                        for(const clipvertex &clipped : polygon)
                        {
                            uint index = projectvertex(clipped);
                            if(index == UINT_MAX) return false;
                            polygonindices.push_back(index);
                        }

                        // A fan from a boundary vertex can skip a straight run of vertices. An interior fan
                        // preserves those subdivisions on their original source mesh or authored edge.
                        bool interiorfan = false, nondegenerate = false;
                        for(size_t i = 1; i + 1 < polygon.size(); ++i)
                        {
                            bool clockwise = uvarea(polygon[0].uv, polygon[i].uv, polygon[i + 1].uv) < 0;
                            nondegenerate |= clockwise;
                            interiorfan |= !clockwise;
                        }
                        if(!nondegenerate) continue;
                        size_t anchor = polygon.size();
                        if(affected && seamfade > 0)
                        {
                            for(size_t i = 0; i < polygon.size(); ++i)
                                if(transition.weight(barycentric(polygon[i].uv, relativeuv, relativearea)) < 0.01f)
                                {
                                    anchor = i;
                                    break;
                                }
                        }
                        if(interiorfan || anchor < polygon.size())
                        {
                            vec2 center(0, 0);
                            float height = 0;
                            for(const clipvertex &v : polygon)
                            {
                                center.add(v.uv);
                                height += v.height;
                            }
                            center.div(float(polygon.size()));
                            height /= float(polygon.size());
                            if(anchor < polygon.size() && !interiorfan)
                            {
                                const clipvertex &start = polygon[anchor];
                                vec2 offset = vec2(center).sub(start.uv);
                                float distance = vec(surface.tangent).mul(offset.x).add(vec(surface.bitangent).mul(offset.y)).magnitude();
                                interiorfan = distance > seamfade &&
                                              transition.weight(barycentric(center, relativeuv, relativearea)) > 0.01f;
                            }
                            if(interiorfan)
                            {
                                bool inside = true;
                                for(size_t i = 0; i < polygon.size(); ++i)
                                {
                                    size_t j = (i + 1)%polygon.size();
                                    if(polygonindices[i] != polygonindices[j] && uvarea(polygon[i].uv, polygon[j].uv, center) >= 0) inside = false;
                                }
                                if(inside)
                                {
                                    uint index = projectvertex(clipvertex(center, height), true);
                                    if(index == UINT_MAX) return false;
                                    size_t start = projectedindices.size();
                                    for(size_t i = 0; i < polygon.size(); ++i)
                                    {
                                        uint a = polygonindices[i], b = polygonindices[(i + 1)%polygon.size()];
                                        if(a == b) continue;
                                        if(winding > 0) swap(a, b);
                                        const clipvertex &startvertex = polygon[i], &endvertex = polygon[(i + 1)%polygon.size()];
                                        if(affected && seamfade > 0 && (startvertex.edges & endvertex.edges & transition.edges))
                                        {
                                            vec2 middle = vec2().lerp(startvertex.uv, endvertex.uv, 0.5f);
                                            vec2 delta = vec2(center).sub(middle), side = vec2(endvertex.uv).sub(startvertex.uv);
                                            auto worlddelta = [&](const vec2 &v)
                                            {
                                                return vec(surface.tangent).mul(v.x).add(vec(surface.bitangent).mul(v.y));
                                            };
                                            float span = worlddelta(delta).project(worlddelta(side).normalize()).magnitude();
                                            if(span > seamfade)
                                            {
                                                float t = seamfade/(2*span);
                                                vec2 uv = vec2(middle).lerp(center, t);
                                                if(uvarea(startvertex.uv, endvertex.uv, uv) < 0 &&
                                                   uvarea(endvertex.uv, center, uv) < 0 && uvarea(center, startvertex.uv, uv) < 0)
                                                {
                                                    float h = (startvertex.height + endvertex.height)*0.5f;
                                                    uint point = projectvertex(clipvertex(uv, h + (height - h)*t), true);
                                                    if(point == UINT_MAX || !emit(a, b, point) || !emit(b, index, point) ||
                                                       !emit(index, a, point)) return false;
                                                    continue;
                                                }
                                            }
                                        }
                                        if(!emit(a, b, index)) return false;
                                    }
                                    size_t triangles = (projectedindices.size() - start)/3;
                                    if(triangles > polygon.size() - 2) seamtriangles += triangles - (polygon.size() - 2);
                                    continue;
                                }
                            }
                        }
                        for(size_t i = 1; i + 1 < polygon.size(); ++i)
                        {
                            uint a = polygonindices[0], b = polygonindices[i], c = polygonindices[i + 1];
                            if(a == b || b == c || c == a || uvarea(polygon[0].uv, polygon[i].uv, polygon[i + 1].uv) >= 0) continue;
                            if(winding > 0) swap(b, c);
                            if(!emit(a, b, c)) return false;
                        }
                    }
                }
                if(projectedindices.size() == indexstart && instancecount == instancestart) return false;
                ++appliedsources;
            }

            size_t workingbytes = projectedvertices.capacity()*sizeof(::vertex) +
                                  (projectedindices.capacity() + fallbackindices.capacity())*sizeof(uint);
            output.projectedbytes = max(output.projectedbytes, workingbytes);
            if(!appliedsources || projectedindices.size() + fallbackindices.size() > size_t(maxindices)) return false;

            geometryprofile::timer batching(geometryprofile::HMM_CACHE, projectedvertices.size());
            generateframes(projectedvertices, projectedindices);
            int vertexbase = vertices.length();
            for(const ::vertex &vertex : projectedvertices) vertices.add(vertex);
            indices.setsize(0);
            cachedelement &cached = output.elements[element];
            for(size_t start = 0; start < projectedindices.size(); start += boundarygroupindices)
            {
                const vec &base = projectedvertices[projectedindices[start]].basepos;
                scaledbounds group = { { base, base, vec(0, 0, 0), vec(0, 0, 0) }, ivec(0, 0, 0), ivec(0, 0, 0) };
                size_t end = min(start + boundarygroupindices, projectedindices.size());
                for(size_t i = start; i < end; ++i)
                {
                    uint index = projectedindices[i];
                    const ::vertex &v = projectedvertices[index];
                    vec delta = vec(v.pos).sub(v.basepos);
                    group.bounds.bbmin.min(v.basepos);
                    group.bounds.bbmax.max(v.basepos);
                    group.bounds.offsetmin.min(delta);
                    group.bounds.offsetmax.max(delta);
                    indices.add(uint(vertexbase) + index);
                }
                cached.boundarygroups.push_back(group);
            }
            for(uint index : fallbackindices) indices.add(index);

            output.draws[element].hmmstate = fallbackindices.empty() ? DEBUG_APPLIED : DEBUG_PARTIAL;
            output.correctedvertices += correctedvertices;
            output.insertedvertices += insertedvertices;
            output.seamtriangles += seamtriangles;
            regionindices += indices.length();
            output.partialtiles += partialtiles;
            output.boundaryindices += projectedindices.size();
            cached.boundaryindices = int(projectedindices.size());
            if(instancecount)
            {
                cached.source = batch.source;
                for(auto &keybucket : buckets)
                {
                    const instancebucket &bucket = keybucket.second;
                    if(bucket.instances.empty()) continue;
                    cached.groups.push_back({ { bucket.bounds, ivec(0, 0, 0), ivec(0, 0, 0) }, uint(output.instances.size()),
                                              uint(bucket.instances.size()), std::get<0>(keybucket.first) });
                    output.instances.insert(output.instances.end(), bucket.instances.begin(), bucket.instances.end());
                }
            }
            return true;
        }

        static void copyauthoredvertices(const vtxarray &va, vector<::vertex> &vertices)
        {
            ::vertex *target = vertices.reserve(va.verts).buf;
            memcpy(target, va.vdata + va.voffset, va.verts*sizeof(::vertex));
            vertices.advance(va.verts);
            loopv(vertices)
            {
                vertices[i].norm.flip();
                vertices[i].tangent.flip();
            }
        }

        static bool setregionbounds(vtxarray &va, regioncache &cache)
        {
            // Keep the registered envelope while streaming and include the actual draw bounds once uploaded.
            float margin = cache.margin*hmmglobalscale;
            const vec &lo = cache.hmmmin, &hi = cache.hmmmaxbounds;
            cache.bbmin = ivec(int(floorf(lo.x - margin)), int(floorf(lo.y - margin)), int(floorf(lo.z - margin)));
            cache.bbmax = ivec(int(ceilf(hi.x + margin)), int(ceilf(hi.y + margin)), int(ceilf(hi.z + margin)));
            va.alphamin = cache.authoredalphamin;
            va.alphamax = cache.authoredalphamax;
            va.refractmin = cache.authoredrefractmin;
            va.refractmax = cache.authoredrefractmax;

            const int alphastart = va.texs + va.blends, refractstart = alphastart + va.alphaback + va.alphafront;
            for(int i = 0; i < int(cache.elements.size()); ++i)
            {
                cachedelement &element = cache.elements[i];
                for(instancegroup &group : element.groups)
                {
                    group.extent.updatescale();
                    cache.bbmin.min(group.extent.bbmin);
                    cache.bbmax.max(group.extent.bbmax);
                }
                for(scaledbounds &group : element.boundarygroups)
                {
                    group.updatescale();
                    cache.bbmin.min(group.bbmin);
                    cache.bbmax.max(group.bbmax);
                    if(i >= alphastart)
                    {
                        va.alphamin.min(group.bbmin);
                        va.alphamax.max(group.bbmax);
                    }
                    if(i >= refractstart)
                    {
                        va.refractmin.min(group.bbmin);
                        va.refractmax.max(group.bbmax);
                    }
                }
            }

            const ivec oldmin = va.geommin, oldmax = va.geommax;
            va.geommin = ivec(cache.authoredmin).min(cache.bbmin);
            va.geommax = ivec(cache.authoredmaxbounds).max(cache.bbmax);
            return va.geommin != oldmin || va.geommax != oldmax;
        }

        static void registerregion(vtxarray *va)
        {
            if(!va->vdata || !va->edata || !va->texelems || regioncaches.count(va)) return;
            int count = va->texs + va->blends + va->alphaback + va->alphafront + va->refract;
            geometryprofile::timer registration(geometryprofile::HMM_REGISTER, count);
            regioncache &cache = regioncaches[va];
            cache.authoredvbo = va->vbuf;
            cache.authoredebo = va->ebuf;
            cache.authoredoffset = va->eoffset;
            cache.authoredmax = va->maxvert;
            cache.authoredtris = va->tris;
            cache.authoredblendtris = va->blendtris;
            cache.authoredmin = cache.bbmin = va->geommin;
            cache.authoredmaxbounds = cache.bbmax = va->geommax;
            cache.authoredalphamin = va->alphamin;
            cache.authoredalphamax = va->alphamax;
            cache.authoredrefractmin = va->refractmin;
            cache.authoredrefractmax = va->refractmax;

            vector<::vertex> vertices;
            copyauthoredvertices(*va, vertices);
            std::vector<vector<uint>> indices(count);
            const uint *authoredindices = va->edata + va->eoffset;
            cache.authored.assign(va->texelems, va->texelems + count);
            cache.batches.resize(count);
            int offset = 0;
            loopi(count)
            {
                const elementset &element = va->texelems[i];
                cache.batches[i].first = offset;
                VSlot &vslot = lookupvslot(element.texture, false);
                VSlot *layer = element.layertexture != USHRT_MAX ? &lookupvslot(element.layertexture, false) : NULL;
                loopj(element.length) indices[i].add(authoredindices[offset + j] - va->voffset);
                surfaces.push_back({ &vslot, layer, element.layer, &vertices, &indices[i] });
                offset += element.length;
            }

            prepareworld();
            float margin = 0;
            vec lo(FLT_MAX, FLT_MAX, FLT_MAX), hi(-FLT_MAX, -FLT_MAX, -FLT_MAX);
            if(!bakecanceled) loopi(count)
            {
                const surfaceregistration &surface = surfaces[i];
                surfacebatch &batch = cache.batches[i];
                const VSlot *primary = projectionvslot(*surface.vslot, surface.layer, surface.layermask);
                if(!primary || !displacementparams(*primary, batch.scale, batch.bias))
                {
                    batch.state = primary ? DEBUG_FAILED : DEBUG_INELIGIBLE;
                    va->texelems[i].hmmstate = batch.state;
                    continue;
                }
                const Shader *shader = surface.vslot->slot->shader;
                if(!shader || !shader->vsstr || !strstr(shader->vsstr, "hmmposition(")) continue;
                batch.source = regionsources.at(primary);
                const Slot &slot = *primary->slot;
                const Slot::Tex &height = slot.sts[depthtexture(slot)];
                batch.heighttexture = height.combined >= 0 ? slot.sts[height.combined].t : height.t;
                batch.authoredprojection = primary == surface.vslot && !(slot.shader->type&SHADER_TRIPLANAR);
                batch.instanceable = i < va->texs && !surface.layer && primary == surface.vslot && glDrawElementsInstanced_ && glVertexAttribDivisor_;
                const sourcemesh &source = batch.source->geometry;
                margin = max(margin, max(fabsf(source.minheight*batch.scale + batch.bias), fabsf(source.maxheight*batch.scale + batch.bias)));
                loopk(3) displacementtexgen(*primary, k, batch.sgen[k], batch.tgen[k]);
                loopvj(indices[i])
                {
                    const vec &position = vertices[indices[i][j]].pos;
                    lo.min(position);
                    hi.max(position);
                }
            }
            if(!bakecanceled && std::any_of(cache.batches.begin(), cache.batches.end(), [](const surfacebatch &batch) { return bool(batch.source); }))
                registerboundaries(cache);
            surfaces.clear();
            if(std::none_of(cache.batches.begin(), cache.batches.end(), [](const surfacebatch &batch) { return bool(batch.source); }))
            {
                cache.prepared = true;
                cache.batches.clear();
                cache.authored.clear();
                return;
            }
            cache.hmmmin = lo;
            cache.hmmmaxbounds = hi;
            cache.margin = margin;
            setregionbounds(*va, cache);
        }

        void endbuild()
        {
            if(conforming())
            {
                if(resident.empty() && preparing.empty())
                {
                    streamedtriangles = 0;
                    streamedjobs = 0;
                }
                loopv(valist) registerregion(valist[i]);
                for(const auto &region : regioncaches) builddisplacementmargin = max(builddisplacementmargin, region.second.margin);
            }
            regionsources.clear();
            buildstats.elapsed = SDL_GetTicks() - buildstats.start;
            prunehmmcache();
            if(hmmdebug && conforming()) reporthmmstatistics();
        }

        static void buildregion(regionjob &job)
        {
            geometryprofile::capture profile(job.profile.get());
            uint64_t started = SDL_GetPerformanceCounter();
            regiongeometry &mesh = job.mesh;
            vector<uint> authored;
            authored.move(mesh.indices);
            mesh.elements.resize(mesh.draws.size());
            size_t regionindices = 0;
            bool hmmactive = false;
            for(size_t i = 0; i < mesh.draws.size(); ++i)
            {
                if(job.canceled.load(std::memory_order_relaxed)) return;
                elementset &draw = mesh.draws[i];
                const surfacebatch &batch = job.batches[i];
                vector<uint> indices;
                loopj(draw.length) indices.add(authored[batch.first + j] - job.voffset);
                draw.hmmstate = batch.state;
                draw.hmmactive = triangulate(batch, mesh.vertices, indices, mesh, i, regionindices, job);
                if(batch.source && !draw.hmmactive)
                {
                    draw.hmmstate = DEBUG_FAILED;
                    if(std::any_of(batch.edges.begin(), batch.edges.end(), [](ushort flags) { return !(flags & invalidprojection); }))
                    {
                        // A late resource-limit failure must not open a previously compatible edge.
                        mesh.draws.clear();
                        return;
                    }
                }
                hmmactive |= draw.hmmactive;
                draw.length = indices.length();
                draw.minvert = UINT_MAX;
                draw.maxvert = 0;
                loopvj(indices)
                {
                    uint index = indices[j] + job.voffset;
                    mesh.indices.add(index);
                    draw.minvert = min(draw.minvert, index);
                    draw.maxvert = max(draw.maxvert, index);
                }
            }
            if(!hmmactive)
            {
                mesh.draws.clear();
                return;
            }
            mesh.maxvert = job.voffset + mesh.vertices.length() - 1;
            loopv(mesh.vertices)
            {
                mesh.vertices[i].norm.flip();
                mesh.vertices[i].tangent.flip();
            }
            mesh.ticks = SDL_GetPerformanceCounter() - started;
        }

        static vec staintileposition(const instance &tile, const vec2 &uv)
        {
            return vec(tile.origin).add(vec(tile.tangent).mul(uv.x)).add(vec(tile.bitangent).mul(uv.y));
        }

        static void buildstainmesh(regionjob &job)
        {
            const regiongeometry &mesh = job.mesh;
            if(mesh.draws.empty() || job.canceled.load(std::memory_order_relaxed)) return;
            struct primitive
            {
                vec lo, hi;
                stainreference reference;
            };
            const int split = job.opaqueelements + job.blendelements;
            int offset = 0;
            loopi(2)
            {
                staintree &tree = job.stains.trees[i];
                std::vector<primitive> primitives;
                int first = i ? split : 0, end = i ? int(mesh.draws.size()) : job.opaqueelements;
                if(i) for(int j = job.opaqueelements; j < split; ++j) offset += mesh.draws[j].length;
                for(int j = first; j < end; ++j)
                {
                    if(job.canceled.load(std::memory_order_relaxed)) return;
                    int limit = offset + mesh.draws[j].length;
                    for(; offset < limit; offset += 3)
                    {
                        vec lo = mesh.vertices[mesh.indices[offset] - job.voffset].basepos, hi = lo;
                        loopk(2)
                        {
                            const vec &pos = mesh.vertices[mesh.indices[offset + k + 1] - job.voffset].basepos;
                            lo.min(pos);
                            hi.max(pos);
                        }
                        primitives.push_back({ lo, hi, { uint(offset) } });
                    }
                    const cachedelement &element = mesh.elements[j];
                    for(const instancegroup &group : element.groups)
                    {
                        const sourcemesh::uvnode &bounds = element.source->geometry.uvnodes.front();
                        for(uint k = group.first; k < group.first + group.count; ++k)
                        {
                            const instance &tile = mesh.instances[k];
                            vec2 low = vec2(tile.tile).add(bounds.lo), high = vec2(tile.tile).add(bounds.hi);
                            vec lo = staintileposition(tile, low), hi = lo;
                            for(const vec2 &uv : { vec2(low.x, high.y), vec2(high.x, low.y), high })
                            {
                                vec pos = staintileposition(tile, uv);
                                lo.min(pos);
                                hi.max(pos);
                            }
                            primitives.push_back({ lo, hi, { k, j, group.reversed } });
                        }
                    }
                }
                if(primitives.empty()) continue;

                auto build = [&](auto &self, uint first, uint count) -> void
                {
                    if(job.canceled.load(std::memory_order_relaxed)) return;
                    vec lo = primitives[first].lo, hi = primitives[first].hi, centerlo = vec(lo).add(hi), centerhi = centerlo;
                    for(uint j = first + 1; j < first + count; ++j)
                    {
                        const primitive &p = primitives[j];
                        lo.min(p.lo);
                        hi.max(p.hi);
                        vec center = vec(p.lo).add(p.hi);
                        centerlo.min(center);
                        centerhi.max(center);
                    }
                    uint node = uint(tree.nodes.size());
                    tree.nodes.push_back({ lo, hi, first, count, 0 });
                    if(count <= 8) return;

                    vec spread = centerhi.sub(centerlo);
                    int axis = spread.x >= spread.y ? 0 : 1;
                    if(spread.z > spread[axis]) axis = 2;
                    uint left = count/2;
                    auto start = primitives.begin() + first;
                    std::nth_element(start, start + left, start + count, [axis](const primitive &a, const primitive &b)
                    {
                        return a.lo[axis] + a.hi[axis] < b.lo[axis] + b.hi[axis];
                    });
                    self(self, first, left);
                    tree.nodes[node].right = uint(tree.nodes.size());
                    self(self, first + left, count - left);
                };
                build(build, 0, uint(primitives.size()));
                if(job.canceled.load(std::memory_order_relaxed)) return;
                tree.references.reserve(primitives.size());
                for(const primitive &p : primitives) tree.references.push_back(p.reference);
            }

            job.stains.vertices.reserve(mesh.vertices.length() - job.authoredverts);
            for(int i = job.authoredverts; i < mesh.vertices.length(); ++i)
            {
                const ::vertex &v = mesh.vertices[i];
                job.stains.vertices.push_back({ v.basepos, vec(v.pos).sub(v.basepos) });
            }
            if(mesh.indices.length())
                job.stains.indices.assign(mesh.indices.getbuf(), mesh.indices.getbuf() + mesh.indices.length());
        }

        static int regionworker(void *)
        {
            SDL_SetThreadPriority(SDL_THREAD_PRIORITY_LOW);
            for(;;)
            {
                SDL_LockMutex(joblock);
                while(!stopping && pending.empty()) SDL_CondWait(jobready, joblock);
                if(stopping)
                {
                    SDL_UnlockMutex(joblock);
                    return 0;
                }
                std::shared_ptr<regionjob> job = std::move(pending.front());
                pending.erase(pending.begin());
                SDL_UnlockMutex(joblock);

                if(!job->canceled.load(std::memory_order_relaxed))
                {
                    buildregion(*job);
                    buildstainmesh(*job);
                }
                job->finished.store(true, std::memory_order_release);
            }
        }

        static void startworkers()
        {
            if(!workers.empty()) return;
            if(!joblock) joblock = SDL_CreateMutex();
            if(!jobready) jobready = SDL_CreateCond();
            if(!joblock || !jobready) return;
            int count = clamp(hmmthreads ? hmmthreads : numcpus - 1, 1, 2);
            loopi(count)
            {
                SDL_Thread *thread = SDL_CreateThread(regionworker, "HMM region", NULL);
                if(thread) workers.push_back(thread);
            }
        }

        static void setactive(vtxarray *va, regioncache &cache, bool active)
        {
            if(active == cache.active) return;
            // Keep the authored CPU data and shared buffer references stable. Only the draw view changes.
            va->vbuf = active ? cache.buffers[0] : cache.authoredvbo;
            va->ebuf = active ? cache.buffers[1] : cache.authoredebo;
            va->eoffset = active ? 0 : cache.authoredoffset;
            va->maxvert = active ? cache.hmmmax : cache.authoredmax;
            const std::vector<elementset> &draws = active ? cache.draws : cache.authored;
            std::copy(draws.begin(), draws.end(), va->texelems);

            int previous = va->tris + va->alphatris;
            size_t element = 0;
            va->tris = 0;
            loopi(va->texs) va->tris += draws[element++].length/3;
            va->blendtris = 0;
            loopi(va->blends) va->blendtris += draws[element++].length/3;
            va->alphabacktris = 0;
            loopi(va->alphaback) va->alphabacktris += draws[element++].length/3;
            va->alphafronttris = 0;
            loopi(va->alphafront) va->alphafronttris += draws[element++].length/3;
            va->refracttris = 0;
            loopi(va->refract) va->refracttris += draws[element++].length/3;
            va->alphatris = va->alphabacktris + va->alphafronttris + va->refracttris;
            wtris += va->tris + va->alphatris - previous;
            cache.active = active;
            // A depth query from the previous draw view cannot establish visibility for this mesh.
            va->query = NULL;
            va->occluded = va->texs ? OCCLUDE_NOTHING : OCCLUDE_GEOM;
            activeregions += active ? 1 : -1;
            cache.shadowrevision = ++shadowrevision;
        }

        static void releasebuffers(vtxarray *va, regioncache &cache)
        {
            setactive(va, cache, false);
            glDeleteBuffers_(3, cache.buffers);
            memset(cache.buffers, 0, sizeof(cache.buffers));
            residentbytes -= cache.gpumemory;
            cache.gpumemory = cache.uploaded = 0;
            cache.elements.clear();
            cache.draws.clear();
            cache.stains = stainmesh();
            std::vector<std::pair<::vertex, bool>>().swap(cache.debugvertices);
            cache.instancecount = cache.boundaryindices = cache.partialtiles = cache.generationticks = 0;
            cache.correctedvertices = cache.insertedvertices = cache.seamtriangles = 0;
            cache.prepared = false;
        }

        static float regiondistance(const regioncache &cache, const vec &position)
        {
            return position.dist_to_bb(cache.bbmin, cache.bbmax);
        }

        static float preparationdistance()
        {
            return hmmdistance + max(hmmprefetchdistance, 64.0f);
        }

        static void canceljob(regioncache &cache)
        {
            if(!cache.job) return;
            cache.job->canceled.store(true, std::memory_order_relaxed);
            SDL_LockMutex(joblock);
            pending.erase(std::remove(pending.begin(), pending.end(), cache.job), pending.end());
            SDL_UnlockMutex(joblock);
            cache.job.reset();
        }

        static void snapshotregion(const vtxarray &va, const regioncache &cache, regionjob &job)
        {
            // The worker must be able to finish cancellation after its VA and vslots have been destroyed.
            job.voffset = va.voffset;
            job.authoredverts = va.verts;
            job.opaqueelements = va.texs;
            job.blendelements = va.blends;
            job.seamfade = hmmseamfade;
            job.debugseams = hmmdebug == 3;
            job.batches = cache.batches;
            job.mesh.draws = cache.authored;
            copyauthoredvertices(va, job.mesh.vertices);
            int count = cache.batches.back().first + cache.authored.back().length;
            const uint *indices = va.edata + cache.authoredoffset;
            uint *target = job.mesh.indices.reserve(count).buf;
            memcpy(target, indices, count*sizeof(uint));
            job.mesh.indices.advance(count);
        }

        static void pumpregions(const vec &position)
        {
            if(!conforming() || hmmdistance <= 0)
            {
                candidates.clear();
                return;
            }
            static constexpr size_t memorylimit = size_t(192) << 20, uploadlimit = size_t(2) << 20;
            size_t uploadbudget = uploadlimit;
            bool boundschanged = false;
            for(size_t i = 0; i < preparing.size();)
            {
                vtxarray *va = preparing[i];
                regioncache &cache = regioncaches.at(va);
                if(regiondistance(cache, position) > preparationdistance())
                {
                    canceljob(cache);
                    if(cache.gpumemory) releasebuffers(va, cache);
                    preparing.erase(preparing.begin() + i);
                    continue;
                }
                if(!uploadbudget || !cache.job->finished.load(std::memory_order_acquire))
                {
                    ++i;
                    continue;
                }
                regionjob &job = *cache.job;
                regiongeometry &mesh = job.mesh;
                geometryprofile::capture profile(job.profile.get());
                // Preserve the authored index base so this vertex buffer also serves the existing sky and decal streams.
                size_t vertexprefix = job.voffset*sizeof(::vertex);
                size_t sizes[] = { size_t(mesh.vertices.length())*sizeof(::vertex), size_t(mesh.indices.length())*sizeof(uint),
                                   mesh.instances.size()*sizeof(instance) };
                size_t bytes = sizes[0] + sizes[1] + sizes[2];
                if(!mesh.draws.empty() && !cache.gpumemory)
                {
                    size_t needed = bytes + vertexprefix;
                    while(residentbytes + needed > memorylimit)
                    {
                        auto farthest = resident.end();
                        float distance = regiondistance(cache, position);
                        for(auto candidate = resident.begin(); candidate != resident.end(); ++candidate)
                        {
                            regioncache &other = regioncaches.at(*candidate);
                            float otherdistance = regiondistance(other, position);
                            if(otherdistance > distance && otherdistance > hmmdistance + hmmhysteresis)
                            {
                                farthest = candidate;
                                distance = otherdistance;
                            }
                        }
                        if(farthest == resident.end()) break;
                        releasebuffers(*farthest, regioncaches.at(*farthest));
                        resident.erase(farthest);
                    }
                    if(residentbytes + needed > memorylimit)
                    {
                        ++i;
                        continue;
                    }
                    glGenBuffers_(3, cache.buffers);
                    loopk(3)
                    {
                        gle::bindvbo(cache.buffers[k]);
                        glBufferData_(GL_ARRAY_BUFFER, sizes[k] + (k == 0 ? vertexprefix : 0), NULL, GL_STATIC_DRAW);
                    }
                    gle::clearvbo();
                    cache.gpumemory = needed;
                    residentbytes += needed;
                }
                if(!mesh.draws.empty())
                {
                    const void *data[] = { mesh.vertices.getbuf(), mesh.indices.getbuf(), mesh.instances.data() };
                    size_t start = 0;
                    geometryprofile::timer upload(geometryprofile::HMM_UPLOAD);
                    loopk(3)
                    {
                        if(cache.uploaded < start + sizes[k] && uploadbudget)
                        {
                            size_t offset = cache.uploaded - start, amount = min(uploadbudget, sizes[k] - offset);
                            gle::bindvbo(cache.buffers[k]);
                            glBufferSubData_(GL_ARRAY_BUFFER, offset + (k == 0 ? vertexprefix : 0), amount,
                                             static_cast<const uchar *>(data[k]) + offset);
                            cache.uploaded += amount;
                            uploadbudget -= amount;
                            upload.items += amount;
                        }
                        start += sizes[k];
                    }
                    gle::clearvbo();
                    if(cache.uploaded != bytes)
                    {
                        ++i;
                        continue;
                    }
                    cache.hmmmax = mesh.maxvert;
                    cache.elements = std::move(mesh.elements);
                    boundschanged |= setregionbounds(*va, cache);
                    cache.draws = std::move(mesh.draws);
                    cache.instancecount = mesh.instances.size();
                    cache.partialtiles = mesh.partialtiles;
                    cache.boundaryindices = mesh.boundaryindices;
                    cache.correctedvertices = mesh.correctedvertices;
                    cache.insertedvertices = mesh.insertedvertices;
                    cache.seamtriangles = mesh.seamtriangles;
                    for(const auto &point : mesh.debugvertices) cache.debugvertices.emplace_back(mesh.vertices[point.first], point.second);
                    cache.stains = std::move(job.stains);
                    cache.stains.instances = std::move(mesh.instances);
                    cache.generationticks = mesh.ticks;
                    resident.push_back(va);
                }
                cache.prepared = true;
                buildstats.peakprojection = max(buildstats.peakprojection, mesh.projectedbytes);
                streamedtriangles += mesh.visitedtriangles;
                ++streamedjobs;
                if(job.profile) geometryprofile::report(*job.profile, "geometry stream");
                cache.job.reset();
                preparing.erase(preparing.begin() + i);
            }
            if(boundschanged) updatevabbs(true);

            struct candidate
            {
                float distance;
                vtxarray *va;
            };
            std::vector<candidate> ordered;
            for(const auto &entry : candidates) ordered.push_back({ entry.second, entry.first });
            candidates.clear();
            if(ordered.empty()) return;
            std::sort(ordered.begin(), ordered.end(), [](const candidate &a, const candidate &b) { return a.distance < b.distance; });
            startworkers();
            if(workers.empty()) return;
            for(const candidate &entry : ordered)
            {
                if(preparing.size() >= workers.size() + 1) break;
                vtxarray *va = entry.va;
                regioncache &cache = regioncaches.at(va);
                if(cache.prepared || cache.job || regiondistance(cache, position) > preparationdistance()) continue;
                auto job = std::make_shared<regionjob>();
                snapshotregion(*va, cache, *job);
                if(geometryprofiling) job->profile = std::make_unique<geometryprofile::measurements>();
                cache.job = job;
                preparing.push_back(va);
                Uint64 start = job->profile ? SDL_GetPerformanceCounter() : 0;
                SDL_LockMutex(joblock);
                if(start)
                {
                    geometryprofile::capture profile(job->profile.get());
                    geometryprofile::record(geometryprofile::HMM_QUEUE, SDL_GetPerformanceCounter() - start, 1);
                }
                pending.push_back(std::move(job));
                SDL_CondSignal(jobready);
                SDL_UnlockMutex(joblock);
            }
        }

        void update(vtxarray *va, const vec &position)
        {
            auto found = regioncaches.find(va);
            if(found == regioncaches.end() || found->second.batches.empty() || drawtex) return;
            regioncache &cache = found->second;
            float distance = regiondistance(cache, position);
            if(cache.prepared && cache.gpumemory)
            {
                bool active = hmmdistance > 0 && distance <= hmmdistance + (cache.active ? hmmhysteresis : 0.0f);
                setactive(va, cache, active);
            }
            if(!cache.prepared && !cache.job && hmmdistance > 0 && distance <= preparationdistance()) candidates[va] = distance;
        }

        bool active(const vtxarray *va)
        {
            auto found = regioncaches.find(va);
            return found != regioncaches.end() && found->second.active;
        }

        uint64_t stainrevision()
        {
            return activeregions && hmmglobalscale > 0 ? shadowrevision : 0;
        }

        static bool stainbounds(const vec &lo, const vec &hi, const vec &bbmin, const vec &bbmax)
        {
            return lo.x <= bbmax.x && hi.x >= bbmin.x && lo.y <= bbmax.y && hi.y >= bbmin.y && lo.z <= bbmax.z && hi.z >= bbmin.z;
        }

        static void visitstaintile(const sourcemesh &mesh, const instance &tile, bool reversed, uint nodeindex,
                                   const vec2 &lo, const vec2 &hi, stainvisitor visit, void *data)
        {
            const sourcemesh::uvnode &node = mesh.uvnodes[nodeindex];
            if(node.lo.x > hi.x || node.hi.x < lo.x || node.lo.y > hi.y || node.hi.y < lo.y) return;
            if(node.right)
            {
                visitstaintile(mesh, tile, reversed, nodeindex + 1, lo, hi, visit, data);
                visitstaintile(mesh, tile, reversed, node.right, lo, hi, visit, data);
                return;
            }
            for(uint i = node.first; i < node.first + node.count; ++i)
            {
                const uint *indices = &mesh.indices[mesh.uvtriangles[i]*3];
                stainvertex triangle[3];
                loopk(3)
                {
                    const sourcemesh::vertex &v = mesh.vertices[indices[k]];
                    vec2 uv = vec2(tile.tile).add(v.repeat).add(v.phase);
                    vec base = staintileposition(tile, uv);
                    triangle[k] = { base, vec(tile.normal).mul(v.height*tile.origin.w + tile.tangent.w) };
                }
                if(reversed) swap(triangle[1], triangle[2]);
                visit(triangle, data);
            }
        }

        void visitstaintriangles(const vec &bbmin, const vec &bbmax, bool transparent, stainvisitor visit, void *data)
        {
            const vec center = vec(bbmin).add(bbmax).mul(0.5f), radius = vec(bbmax).sub(center);
            for(const vtxarray *va : resident)
            {
                const regioncache &cache = regioncaches.at(va);
                if(!cache.active || !stainbounds(vec(cache.authoredmin), vec(cache.authoredmaxbounds), bbmin, bbmax)) continue;

                const stainmesh &mesh = cache.stains;
                const staintree &tree = mesh.trees[transparent ? 1 : 0];
                if(tree.nodes.empty()) continue;
                auto query = [&](auto &self, uint index) -> void
                {
                    const staintree::node &node = tree.nodes[index];
                    if(!stainbounds(node.lo, node.hi, bbmin, bbmax)) return;
                    if(node.right)
                    {
                        self(self, index + 1);
                        self(self, node.right);
                        return;
                    }
                    for(uint j = node.first; j < node.first + node.count; ++j)
                    {
                        const stainreference &ref = tree.references[j];
                        if(ref.tileelement < 0)
                        {
                            stainvertex triangle[3];
                            loopk(3)
                            {
                                uint vertex = mesh.indices[ref.index + k] - va->voffset;
                                triangle[k] = vertex < uint(va->verts) ?
                                    stainvertex{ va->vdata[vertex + va->voffset].pos, vec(0, 0, 0) } : mesh.vertices[vertex - va->verts];
                            }
                            visit(triangle, data);
                            continue;
                        }

                        const instance &tile = mesh.instances[ref.index];
                        const sourcemesh &source = cache.elements[ref.tileelement].source->geometry;
                        vec u(tile.tangent), v(tile.bitangent), n;
                        n.cross(u, v);
                        float area = n.squaredlen();
                        if(area <= 0) continue;
                        vec uaxis = vec().cross(v, n).div(area), vaxis = vec().cross(n, u).div(area);
                        vec relative = vec(center).sub(vec(tile.origin));
                        vec2 uv(uaxis.dot(relative) - tile.tile.x, vaxis.dot(relative) - tile.tile.y);
                        vec2 extent(uaxis.absdot(radius), vaxis.absdot(radius));
                        visitstaintile(source, tile, ref.reversed, 0, vec2(uv).sub(extent), vec2(uv).add(extent), visit, data);
                    }
                };
                query(query, 0);
            }
        }

        const uint *authoredindices(const vtxarray &va, int element, int offset, uint &length)
        {
            auto found = regioncaches.find(&va);
            if(found != regioncaches.end() && !found->second.authored.empty())
            {
                const regioncache &cache = found->second;
                length = cache.authored[element].length;
                return va.edata + cache.authoredoffset + cache.batches[element].first;
            }
            length = va.texelems[element].length;
            return va.edata + va.eoffset + offset;
        }

        bool exportgeometry(const vtxarray &va, vector<::vertex> &vertices, vector<uint> &indices, vector<uint> &lengths)
        {
            if(!va.texs) return false;
            auto found = regioncaches.find(&va);
            if(found == regioncaches.end() || found->second.batches.empty()) return false;
            const regioncache &cache = found->second;
            regionjob job;
            snapshotregion(va, cache, job);
            buildregion(job);
            regiongeometry &mesh = job.mesh;
            if(mesh.draws.empty()) return false;

            vertices.move(mesh.vertices);
            if(hmmglobalscale != 1.0f) loopv(vertices)
            {
                ::vertex &v = vertices[i];
                v.pos.sub(v.basepos).mul(hmmglobalscale).add(v.basepos);
            }
            int offset = 0;
            loopi(va.texs)
            {
                const elementset &element = mesh.draws[i];
                uint length = element.length;
                const uint *source = !element.hmmactive || mesh.elements[i].source
                    ? authoredindices(va, i, offset, length) : (length ? mesh.indices.getbuf() + offset : NULL);
                loopj(length) indices.add(source[j] - va.voffset);
                lengths.add(length);
                offset += element.length;
            }
            return true;
        }


        struct gpuvertex
        {
            vec position;
            vec2 slope, repeat;
        };

        static void uploadsource(sourceentry &entry)
        {
            if(entry.buffer) return;
            const sourcemesh &mesh = entry.geometry;
            std::vector<gpuvertex> vertices;
            vertices.reserve(mesh.vertices.size());
            for(const auto &v : mesh.vertices) vertices.push_back({ vec(v.phase.x, v.phase.y, v.height), vec2(0, 0), v.repeat });

            std::vector<vec> normals(vertices.size(), vec(0, 0, 0));
            for(size_t i = 0; i < mesh.indices.size(); i += 3)
            {
                uint a = mesh.indices[i], b = mesh.indices[i + 1], c = mesh.indices[i + 2];
                const auto &p = mesh.vertices[a], &q = mesh.vertices[b], &r = mesh.vertices[c];
                vec ab(q.uv.x - p.uv.x, q.uv.y - p.uv.y, q.height - p.height), ac(r.uv.x - p.uv.x, r.uv.y - p.uv.y, r.height - p.height), normal;
                normal.cross(ab, ac);
                normals[a].add(normal);
                normals[b].add(normal);
                normals[c].add(normal);
            }
            wrapnormals(mesh, normals);
            for(size_t i = 0; i < vertices.size(); ++i)
            {
                const vec &n = normals[i];
                if(n.z != 0) vertices[i].slope = vec2(-n.x/n.z, -n.y/n.z);
            }

            entry.indexoffset = vertices.size()*sizeof(gpuvertex);
            bool shortindices = vertices.size() <= size_t(USHRT_MAX) + 1;
            entry.indextype = shortindices ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
            size_t indexbytes = mesh.indices.size()*(shortindices ? sizeof(ushort) : sizeof(uint));
            entry.gpubytes = entry.indexoffset + indexbytes;
            glGenBuffers_(1, &entry.buffer);
            gle::bindvbo(entry.buffer);
            glBufferData_(GL_ARRAY_BUFFER, entry.gpubytes, NULL, GL_STATIC_DRAW);
            glBufferSubData_(GL_ARRAY_BUFFER, 0, entry.indexoffset, vertices.data());
            if(shortindices)
            {
                std::vector<ushort> indices(mesh.indices.begin(), mesh.indices.end());
                glBufferSubData_(GL_ARRAY_BUFFER, entry.indexoffset, indexbytes, indices.data());
            }
            else glBufferSubData_(GL_ARRAY_BUFFER, entry.indexoffset, indexbytes, mesh.indices.data());
        }

        struct profilequery
        {
            GLuint ids[2] = {};
            profilestage stage;
            unsigned int globalframe;
            profiling::Pass globalpass;
            profiling::LegacyResult legacy;
        };

        struct profileframe
        {
            profilesample sample;
            std::vector<profilequery> queries;
            GLuint end = 0;
            int used = 0;
            uint incomplete = 0;
        };

        profilesample *profile = NULL;
        static profileframe profileframes[4], *currentprofile = NULL;
        static int profilehead = 0, pendingprofiles = 0;
        static profilesample lastprofile;
        static bool lastprofilevalid = false, lastgputiming = false;
        static uint lastprofileincomplete = 0;
        static uint64_t lastprofilens[NUM_PROFILE_STAGES];

        static bool profiletimestamps()
        {
            return hasTQ && glQueryCounter_ && glGetQueryObjectui64v_;
        }

        static void publishprofile(const profileframe &frame)
        {
            lastprofile = frame.sample;
            lastprofilevalid = true;
            lastgputiming = profiletimestamps();
            lastprofileincomplete = frame.incomplete;
            memset(lastprofilens, 0, sizeof(lastprofilens));
            loopi(frame.used)
            {
                const profilequery &query = frame.queries[i];
                const uint64_t start = profiling::queryresult(query.ids[0]), end = profiling::queryresult(query.ids[1]);
                if(end >= start)
                {
                    lastprofilens[query.stage] += end - start;
                    if(query.globalframe) profiling::record(query.globalframe, query.globalpass, double(end - start)*1e-6);
                    if(query.legacy.value) query.legacy.publish(float(end - start)*1e-6f);
                }
                else lastprofileincomplete |= 1u<<query.stage;
            }
        }

        void beginprofile()
        {
            if(!hmmprofile && !hmmdebug) return;
            constexpr int capacity = sizeof(profileframes)/sizeof(profileframes[0]);
            while(pendingprofiles)
            {
                const profileframe &frame = profileframes[profilehead];
                GLint available = 0;
                glGetQueryObjectiv_(frame.end, GL_QUERY_RESULT_AVAILABLE, &available);
                if(!available) break;
                publishprofile(frame);
                profilehead = (profilehead + 1) % capacity;
                --pendingprofiles;
            }
            if(pendingprofiles == capacity) return;
            currentprofile = &profileframes[(profilehead + pendingprofiles) % capacity];
            currentprofile->sample = profilesample();
            currentprofile->used = 0;
            currentprofile->incomplete = 0;
            profile = &currentprofile->sample;
        }

        void endprofile()
        {
            if(!profile) return;
            if(currentprofile->used)
            {
                if(!currentprofile->end) glGenQueries_(1, &currentprofile->end);
                glQueryCounter_(currentprofile->end, GL_TIMESTAMP);
                ++pendingprofiles;
            }
            else publishprofile(*currentprofile);
            currentprofile = NULL;
            profile = NULL;
        }

        profiletimer::profiletimer(profilestage stage, bool enabled) : index(-1)
        {
            if(!profile || !enabled || !profiletimestamps()) return;
            if(currentprofile->used == 2048)
            {
                currentprofile->incomplete |= 1u<<stage;
                return;
            }
            index = currentprofile->used++;
            if(index == int(currentprofile->queries.size())) currentprofile->queries.emplace_back();
            profilequery &query = currentprofile->queries[index];
            if(!query.ids[0]) glGenQueries_(2, query.ids);
            query.stage = stage;
            query.globalframe = 0;
            query.legacy = {};
            glQueryCounter_(query.ids[0], GL_TIMESTAMP);
        }

        profiletimer::~profiletimer()
        {
            finish();
        }

        bool profiletimer::share(profiling::Pass pass, const char *legacyname)
        {
            if(index < 0 || !profiling::recordingframe) return false;
            profilequery &query = currentprofile->queries[index];
            query.globalpass = pass;
            query.globalframe = profiling::track(pass);
            if(query.globalframe && legacyname) query.legacy = profiling::legacyresult(legacyname);
            return query.globalframe != 0;
        }

        void profiletimer::finish()
        {
            if(index < 0) return;
            glQueryCounter_(currentprofile->queries[index].ids[1], GL_TIMESTAMP);
            index = -1;
        }

        int boundaryindices(const vtxarray *va, int element)
        {
            auto found = regioncaches.find(va);
            if(found == regioncaches.end() || !found->second.active || element >= int(found->second.elements.size())) return 0;
            return found->second.elements[element].boundaryindices;
        }

        static int shadowboundsmask(const ivec &bbmin, const ivec &bbmax)
        {
            switch(shadowmapping)
            {
                case SM_CASCADE: return calcbbcsmsplits(bbmin, bbmax);
                case SM_SPOT:
                case SM_CUBEMAP:
                    if(smdistcull && shadoworigin.dist_to_bb(bbmin, bbmax) > shadowradius) return 0;
                    if(shadowmapping == SM_SPOT) return !smbbcull || bbinsidespot(shadoworigin, shadowdir, shadowspot, bbmin, bbmax);
                    return smbbcull ? calcbbsidemask(bbmin, bbmax, shadoworigin, shadowbias) : 0x3F;
                default: return 0;
            }
        }

        shadowstate captureshadowstate()
        {
            shadowstate state;
            if(!hmmshadowmaps) return state;
            state.displaced = true;
            state.camera = camera1->o;
            state.revision = shadowrevision;
            state.distance = hmmdistance;
            state.fade = min(hmmfadedistance, hmmdistance);
            return state;
        }

        shadowgeometry getshadowgeometry(const vtxarray &va)
        {
            if(!hmmshadowmaps)
            {
                auto found = regioncaches.find(&va);
                if(found != regioncaches.end() && found->second.active)
                {
                    const regioncache &cache = found->second;
                    return { cache.authoredvbo, cache.authoredebo, cache.authoredoffset, cache.authoredmax, cache.authoredtris,
                             cache.authoredblendtris, cache.authored.data() };
                }
            }
            return { va.vbuf, va.ebuf, va.eoffset, va.maxvert, va.tris, va.blendtris, va.texelems };
        }

        int shadowchanges(const vtxarray *va, const shadowstate &previous, const shadowstate &current)
        {
            auto found = regioncaches.find(va);
            if(found == regioncaches.end()) return 0;
            const regioncache &cache = found->second;
            if(cache.shadowrevision > previous.revision) return shadowboundsmask(cache.bbmin, cache.bbmax);
            if(!cache.active || hmmglobalscale == 0 ||
               (previous.camera == current.camera && previous.distance == current.distance && previous.fade == current.fade)) return 0;

            // A camera move can change any vertex inside either displacement sphere.
            // The VA's authored fallback stays flat, but clipped boundary vertices also fade.
            if(current.camera.dist_to_bb(cache.bbmin, cache.bbmax) > current.distance &&
               previous.camera.dist_to_bb(cache.bbmin, cache.bbmax) > previous.distance) return 0;
            return shadowboundsmask(cache.bbmin, cache.bbmax);
        }

        static int groupmode(const instancegroup &group, bool view, bool shadow)
        {
            const scaledbounds &extent = group.extent;
            if(view && isvisiblebb(extent.bbmin, ivec(extent.bbmax).sub(extent.bbmin)) == VFC_NOT_VISIBLE) return 0;
            if(shadow && !(shadowboundsmask(extent.bbmin, extent.bbmax)&(1<<shadowside))) return 0;
            return camera1->o.dist_to_bb(extent.bbmin, extent.bbmax) <= hmmdistance ? 1 : 2;
        }

        bool visitbasegeometry(const vtxarray &va, basegeometryvisitor visit, void *data)
        {
            auto found = regioncaches.find(&va);
            if(found == regioncaches.end() || !found->second.active) return false;
            const regioncache &cache = found->second;
            const stainmesh &mesh = cache.stains;
            size_t offset = 0;
            loopi(cache.draws.size())
            {
                const elementset &draw = cache.draws[i];
                const size_t end = offset + draw.length;
                for(; offset + 2 < end; offset += 3)
                {
                    stainvertex triangle[3];
                    loopk(3)
                    {
                        const uint index = mesh.indices[offset + k] - va.voffset;
                        triangle[k] = index < uint(va.verts) ?
                            stainvertex{ va.vdata[index + va.voffset].basepos, vec(0, 0, 0) } : mesh.vertices[index - va.verts];
                    }
                    visit(i, triangle, data);
                }
                const cachedelement &element = cache.elements[i];
                if(!element.source) continue;
                const sourcemesh &source = element.source->geometry;
                for(const instancegroup &group : element.groups)
                {
                    const int mode = groupmode(group, true, false);
                    if(!mode) continue;
                    for(uint j = group.first; j < group.first + group.count; ++j)
                    {
                        const instance &tile = mesh.instances[j];
                        for(size_t first = 0; first + 2 < source.indices.size(); first += 3)
                        {
                            stainvertex triangle[3];
                            loopk(3)
                            {
                                const sourcemesh::vertex &v = source.vertices[source.indices[first + k]];
                                const vec2 uv = vec2(tile.tile).add(v.repeat).add(v.phase);
                                const vec base = staintileposition(tile, uv);
                                triangle[k] = { base, vec(tile.normal).mul(mode == 1 ? v.height*tile.origin.w + tile.tangent.w : 0.0f) };
                            }
                            if(group.reversed) swap(triangle[1], triangle[2]);
                            visit(i, triangle, data);
                        }
                    }
                }
            }
            return true;
        }

        void drawshadowindices(vtxarray *va)
        {
            if(!va->tris) return;
            const regioncache &cache = regioncaches.at(va);
            int first = 0, end = 0;
            bool boundaryrun = false;
            auto flush = [&]()
            {
                if(end == first) return;
                {
                    profiletimer timer(PROFILE_BOUNDARY, boundaryrun);
                    glDrawRangeElements_(GL_TRIANGLES, va->minvert, va->maxvert, end - first, GL_UNSIGNED_INT, (uint *)0 + va->eoffset + first);
                }
                glde++;
                if(profile)
                {
                    profile->shadowtris += (end - first)/3;
                    ++profile->shadowdraws;
                    if(boundaryrun) profile->shadowboundarytris += (end - first)/3;
                }
            };
            auto submit = [&](int offset, int count, bool boundary)
            {
                if(!count) return;
                if(!profile) boundary = false;
                if(offset != end || boundary != boundaryrun)
                {
                    flush();
                    first = offset;
                    boundaryrun = boundary;
                }
                end = offset + count;
            };
            int offset = 0;
            const int side = 1<<shadowside;
            loopi(va->texs)
            {
                const cachedelement &element = cache.elements[i];
                int projectedend = offset + element.boundaryindices;
                for(const scaledbounds &group : element.boundarygroups)
                {
                    int count = min(projectedend - offset, boundarygroupindices);
                    if(shadowboundsmask(group.bbmin, group.bbmax)&side) submit(offset, count, true);
                    offset += count;
                }
                int fallback = va->texelems[i].length - element.boundaryindices;
                submit(offset, fallback, false);
                offset += fallback;
            }
            flush();
        }

        int drawinstances(const vtxarray *va, int first, int count, instancepass pass)
        {
            auto found = regioncaches.find(va);
            if(found == regioncaches.end() || !found->second.active || !found->second.instancecount) return 0;
            const regioncache &cache = found->second;
            bool material = pass == INSTANCE_MATERIAL || pass == INSTANCE_VIEW || pass == INSTANCE_GBUFFER;
            bool texcoord = material || pass == INSTANCE_HEIGHT;
            bool view = pass == INSTANCE_DEPTH || pass == INSTANCE_VIEW || pass == INSTANCE_GBUFFER;
            bool shadow = pass == INSTANCE_SHADOW;
            bool measure = profile && (pass == INSTANCE_GBUFFER || pass == INSTANCE_DEPTH || shadow);
            int attributes = material ? 5 : 4;
            uint64_t triangles = 0, instancesdrawn = 0, instancesculled = 0, flat = 0;
            bool bound = false;
            for(int i = first, end = min(first + count, int(cache.elements.size())); i < end; ++i)
            {
                const cachedelement &element = cache.elements[i];
                if(!element.source) continue;
                sourceentry &source = *element.source;
                int currentmode = 0;
                bool reversed = false;
                for(size_t groupindex = 0; groupindex < element.groups.size();)
                {
                    const instancegroup &group = element.groups[groupindex++];
                    int mode = groupmode(group, view, shadow);
                    if(!mode)
                    {
                        if(measure) instancesculled += group.count;
                        continue;
                    }
                    bool displaced = mode == 1;
                    uint instances = group.count;
                    while(groupindex < element.groups.size())
                    {
                        const instancegroup &next = element.groups[groupindex];
                        if(next.reversed != group.reversed || mode != groupmode(next, view, shadow)) break;
                        instances += next.count;
                        ++groupindex;
                    }
                    if(!bound)
                    {
                        gle::disabletexcoord1();
                        if(texcoord) gle::disabletexcoord0();
                        if(material)
                        {
                            gle::disablenormal();
                            gle::disabletangent();
                        }
                        loopk(attributes) glEnableVertexAttribArray_(8 + k);
                        glEnableVertexAttribArray_(13);
                        glEnableVertexAttribArray_(14);
                        loopk(4) glVertexAttribDivisor_(8 + k, 1);
                        glVertexAttribDivisor_(13, 1);
                        bound = true;
                    }
                    if(!currentmode)
                    {
                        uploadsource(source);
                        gle::bindvbo(source.buffer);
                        gle::bindebo(source.buffer);
                        gle::vertexpointer(sizeof(gpuvertex), (const vec *)0);
                        if(material) glVertexAttribPointer_(12, 2, GL_FLOAT, GL_FALSE, sizeof(gpuvertex), (const void *)offsetof(gpuvertex, slope));
                        glVertexAttribPointer_(14, 2, GL_FLOAT, GL_FALSE, sizeof(gpuvertex), (const void *)offsetof(gpuvertex, repeat));
                        gle::bindvbo(cache.buffers[2]);
                    }
                    // Flat instances keep the same footprint as displaced instances when fading across groups.
                    if(mode != currentmode) LOCALPARAMF(hmmsource, float(mode));
                    currentmode = mode;
                    if(group.reversed != reversed)
                    {
                        reversed = group.reversed;
                        glFrontFace(reversed ? GL_CCW : GL_CW);
                    }
                    size_t instancestart = size_t(group.first)*sizeof(instance);
                    loopk(4) glVertexAttribPointer_(8 + k, 4, GL_FLOAT, GL_FALSE, sizeof(instance), (const void *)(instancestart + k*sizeof(vec4)));
                    glVertexAttribPointer_(13, 2, GL_FLOAT, GL_FALSE, sizeof(instance), (const void *)(instancestart + offsetof(instance, tile)));
                    GLsizei indices = GLsizei(source.geometry.indices.size());
                    {
                        profiletimer timer(PROFILE_INSTANCES, measure);
                        glDrawElementsInstanced_(GL_TRIANGLES, indices, source.indextype, (const void *)source.indexoffset, instances);
                    }
                    triangles += uint64_t(indices/3)*instances;
                    glde++;
                    if(measure)
                    {
                        instancesdrawn += instances;
                        if(!displaced && pass == INSTANCE_GBUFFER) flat += instances;
                        if(shadow) ++profile->shadowdraws;
                    }
                }
                if(reversed) glFrontFace(GL_CW);
            }
            if(bound)
            {
                LOCALPARAMF(hmmsource, 0.0f);
                loopk(4) glVertexAttribDivisor_(8 + k, 0);
                glVertexAttribDivisor_(13, 0);
                loopk(attributes) glDisableVertexAttribArray_(8 + k);
                glDisableVertexAttribArray_(13);
                glDisableVertexAttribArray_(14);
                gle::bindvbo(va->vbuf);
                gle::bindebo(va->ebuf);
                const ::vertex *world = NULL;
                gle::vertexpointer(sizeof(::vertex), world->pos.v);
                gle::enabletexcoord1();
                if(texcoord) gle::enabletexcoord0();
                if(material)
                {
                    gle::enablenormal();
                    gle::enabletangent();
                }
            }
            if(measure)
            {
                if(shadow)
                {
                    profile->shadowinstances += instancesdrawn;
                    profile->shadowculled += instancesculled;
                    profile->shadowinstancetris += triangles;
                    profile->shadowtris += triangles;
                }
                else if(pass == INSTANCE_DEPTH)
                {
                    profile->depthinstances += instancesdrawn;
                    profile->depthculled += instancesculled;
                    profile->depthinstancetris += triangles;
                    profile->depthtris += triangles;
                }
                else
                {
                    profile->maininstances += instancesdrawn;
                    profile->mainculled += instancesculled;
                    profile->flatinstances += flat;
                    profile->maininstancetris += triangles;
                    profile->maintris += triangles;
                }
            }
            return int(min(triangles, uint64_t(INT_MAX)));
        }

        void cleanupgpu()
        {
            for(vtxarray *va : preparing) canceljob(regioncaches.at(va));
            if(!workers.empty())
            {
                SDL_LockMutex(joblock);
                stopping = true;
                SDL_CondBroadcast(jobready);
                SDL_UnlockMutex(joblock);
                for(SDL_Thread *thread : workers) SDL_WaitThread(thread, NULL);
                workers.clear();
                stopping = false;
            }
            if(joblock) SDL_DestroyMutex(joblock);
            if(jobready) SDL_DestroyCond(jobready);
            joblock = NULL;
            jobready = NULL;
            for(vtxarray *va : preparing) if(regioncaches.at(va).gpumemory) releasebuffers(va, regioncaches.at(va));
            for(vtxarray *va : resident) releasebuffers(va, regioncaches.at(va));
            candidates.clear();
            preparing.clear();
            resident.clear();
            for(auto &source : sourcecache) source.second->releasegpu();
            for(profileframe &frame : profileframes)
            {
                for(const profilequery &query : frame.queries) glDeleteQueries_(2, query.ids);
                if(frame.end) glDeleteQueries_(1, &frame.end);
                frame = profileframe();
            }
            profilehead = pendingprofiles = 0;
            currentprofile = NULL;
            profile = NULL;
            lastprofilevalid = false;
        }

        void remove(vtxarray *va)
        {
            auto found = regioncaches.find(va);
            if(found == regioncaches.end()) return;
            canceljob(found->second);
            if(found->second.gpumemory) releasebuffers(va, found->second);
            va->geommin = found->second.authoredmin;
            va->geommax = found->second.authoredmaxbounds;
            va->alphamin = found->second.authoredalphamin;
            va->alphamax = found->second.authoredalphamax;
            va->refractmin = found->second.authoredrefractmin;
            va->refractmax = found->second.authoredrefractmax;
            candidates.erase(va);
            preparing.erase(std::remove(preparing.begin(), preparing.end(), va), preparing.end());
            resident.erase(std::remove(resident.begin(), resident.end(), va), resident.end());
            regioncaches.erase(found);
        }

        static void rebuildregions()
        {
            if(conforming())
            {
                beginbuild();
                endbuild();
            }
            updatevabbs(true);
            clearshadowcache();
        }

        void refresh()
        {
            loopv(valist) remove(valist[i]);
            rebuildregions();
        }

        static void seamfadechanged()
        {
            static float appliedwidth = 4.0f;
            if(!finitefloat(hmmseamfade)) hmmseamfade = appliedwidth;
            if(appliedwidth == hmmseamfade) return;
            appliedwidth = hmmseamfade;
            if(conforming()) refresh();
        }

        static void scalechanged()
        {
            static float appliedscale = 1.0f;
            if(!finitefloat(hmmglobalscale)) hmmglobalscale = 1.0f;
            if(appliedscale == hmmglobalscale) return;
            appliedscale = hmmglobalscale;
            if(!conforming() || regioncaches.empty()) return;
            loopv(valist)
            {
                vtxarray *va = valist[i];
                auto region = regioncaches.find(va);
                if(region == regioncaches.end() || region->second.batches.empty()) continue;
                regioncache &cache = region->second;
                setregionbounds(*va, cache);
                if(cache.active)
                {
                    va->query = NULL;
                    va->occluded = va->texs ? OCCLUDE_NOTHING : OCCLUDE_GEOM;
                }
            }
            updatevabbs(true);
            clearshadowcache();
        }

        static const char *const generationchange = "HMM refinement";

        static bool generationpending()
        {
            return hmmqualitypending != hmmquality || hmmmaxtrispending != hmmmaxtris ||
                   hmmglobalthresholdpending != hmmglobalthreshold;
        }

        void cancelgeneration()
        {
            hmmqualitypending = hmmquality;
            hmmmaxtrispending = hmmmaxtris;
            hmmglobalthresholdpending = hmmglobalthreshold;
            removechange(generationchange);
        }

        static void generationchanged(bool rebuild)
        {
            static int appliedquality = maxmeshquality;
            static int appliedmaxtris = defaultmaxtris;
            static int appliedmaxtexsize = defaultmaxtexsize;
            static float appliedthreshold = 1.0f;
            if(!finitefloat(hmmglobalthreshold)) hmmglobalthreshold = appliedthreshold;
            if(appliedquality == hmmquality && appliedmaxtris == hmmmaxtris && appliedmaxtexsize == hmmmaxtexsize &&
               appliedthreshold == hmmglobalthreshold) return;
            if(appliedquality != hmmquality) appliedquality = hmmqualitypending = hmmquality;
            if(appliedmaxtris != hmmmaxtris) appliedmaxtris = hmmmaxtrispending = hmmmaxtris;
            appliedmaxtexsize = hmmmaxtexsize;
            if(appliedthreshold != hmmglobalthreshold) appliedthreshold = hmmglobalthresholdpending = hmmglobalthreshold;
            if(!generationpending()) removechange(generationchange);

            // Join canceled boundary jobs before releasing their source meshes.
            cleanupgpu();
            loopv(valist) remove(valist[i]);
            invalidate();
            sourcecache.clear();
            inspectedmesh = mesh();
            inspectedstats = statistics();
            if(rebuild && conforming() && !valist.empty()) rebuildregions();
        }

        void commitgeneration(bool rebuild)
        {
            if(!generationpending()) return;
            hmmquality = hmmqualitypending;
            hmmmaxtris = hmmmaxtrispending;
            hmmglobalthreshold = hmmglobalthresholdpending;
            generationchanged(rebuild);
        }

        static void pendinggenerationchanged()
        {
            if(!finitefloat(hmmglobalthresholdpending)) hmmglobalthresholdpending = hmmglobalthreshold;
            if(!generationpending()) removechange(generationchange);
            else if(applydialog && conforming() && !valist.empty()) addchange(generationchange, CHANGE_HMM);
            else commitgeneration(true);
        }

        bool reloadheightmap(const Texture *texture)
        {
            std::set<const sourceentry *> sources;
            for(const auto &entry : regioncaches) for(const surfacebatch &batch : entry.second.batches)
                if(batch.heighttexture == texture && batch.source) sources.insert(batch.source.get());
            if(sources.empty()) return false;

            for(auto name = sourcesbyname.begin(); name != sourcesbyname.end();)
            {
                if(sources.count(name->second.lock().get())) name = sourcesbyname.erase(name);
                else ++name;
            }
            loopv(valist)
            {
                auto region = regioncaches.find(valist[i]);
                if(region == regioncaches.end()) continue;
                const auto &batches = region->second.batches;
                if(std::any_of(batches.begin(), batches.end(), [&](const surfacebatch &batch) { return sources.count(batch.source.get()) != 0; }))
                    remove(valist[i]);
            }
            beginbuild();
            endbuild();
            updatevabbs(true);
            clearshadowcache();
            return true;
        }

        void prepareframe()
        {
            if(!drawtex) pumpregions(camera1->o);
        }

        void renderdebug()
        {
            if(!::hmm || !hmmdebug) return;

            bool seams = hmmdebug == 3;
            Shader *heightshader = hmmdebug == 2 ? useshaderbyname("hmmheight") : NULL;
            if(hmmdebug == 2 && (!heightshader || !heightshader->loaded())) return;
            Shader *outlineshader = !heightshader ? useshaderbyname("hmmoutline") : NULL;
            if(!heightshader && (!outlineshader || !outlineshader->loaded())) return;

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
                for(int i = 0; i < elements; ++i)
                {
                    const elementset &element = va->texelems[i];
                    if(seams)
                    {
                        int length = boundaryindices(va, i);
                        if(length)
                        {
                            gle::colorub(80, 140, 255);
                            glDrawRangeElements_(GL_TRIANGLES, element.minvert, element.maxvert, length, GL_UNSIGNED_INT,
                                                 (uint *)0 + va->eoffset + offset);
                        }
                        offset += element.length;
                        continue;
                    }
                    if(heightshader)
                    {
                        if(!element.hmmactive) { offset += element.length; continue; }
                        bool alphachannel = false;
                        Texture *texture = debugheighttexture(element, alphachannel);
                        if(!texture) { offset += element.length; continue; }
                        glBindTexture(GL_TEXTURE_2D, texture->id);
                        LOCALPARAMF(heightchannel, alphachannel ? 1.0f : 0.0f);
                    }
                    else switch(element.hmmstate)
                    {
                        case DEBUG_APPLIED: gle::colorub(64, 255, 64); break;
                        case DEBUG_PARTIAL: gle::colorub(255, 224, 32); break;
                        case DEBUG_FAILED: gle::colorub(255, 48, 48); break;
                        default: gle::colorub(144, 144, 144); break;
                    }
                    if(element.length)
                        glDrawRangeElements_(GL_TRIANGLES, element.minvert, element.maxvert, element.length, GL_UNSIGNED_INT,
                                             (uint *)0 + va->eoffset + offset);
                    if(element.hmmactive) drawinstances(va, i, 1, heightshader ? INSTANCE_HEIGHT : INSTANCE_POSITION);
                    offset += element.length;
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
            if(seams)
            {
                ldrnotextureshader->set();
                glDepthMask(GL_FALSE);
                if(!dtoutline) glDisable(GL_DEPTH_TEST);
                gle::defvertex();
                gle::defcolor(4, GL_UNSIGNED_BYTE);
                gle::begin(GL_LINES);
                for(vtxarray *va = visibleva; va; va = va->next)
                {
                    auto region = regioncaches.find(va);
                    if(va->occluded >= OCCLUDE_BB || region == regioncaches.end()) continue;
                    const regioncache &cache = region->second;
                    for(const surfacebatch &batch : cache.batches)
                    {
                        const uint *indices = va->edata + cache.authoredoffset + batch.first;
                        for(size_t i = 0; i < batch.edges.size(); ++i)
                        {
                            ushort flags = batch.edges[i];
                            if(flags & invalidprojection) continue;
                            loopk(3)
                            {
                                uint a = indices[3*i + k], b = indices[3*i + (k + 1)%3];
                                auto policy = boundarypolicy((flags >> (boundarypolicyshift + 2*k)) & 3);
                                bvec4 color;
                                switch(policy)
                                {
                                    case BOUNDARY_CONTINUOUS: color = bvec4(64, 255, 64, 255); break;
                                    case BOUNDARY_ATTENUATE: color = bvec4(255, 160, 32, 255); break;
                                    case BOUNDARY_VANILLA: color = bvec4(255, 64, 64, 255); break;
                                    case BOUNDARY_REGION: color = cache.active ? bvec4(32, 224, 255, 255) : bvec4(128, 144, 160, 255); break;
                                }
                                gle::attrib(va->vdata[a].pos);
                                gle::attrib(color);
                                gle::attrib(va->vdata[b].pos);
                                gle::attrib(color);
                            }
                        }
                    }
                }
                gle::end();

                gle::defvertex();
                gle::defcolor(4, GL_UNSIGNED_BYTE);
                GLfloat pointsize;
                glGetFloatv(GL_POINT_SIZE, &pointsize);
                glPointSize(4.0f);
                gle::begin(GL_POINTS);
                float range = min(hmmfadedistance, hmmdistance);
                for(vtxarray *va = visibleva; va; va = va->next)
                {
                    if(va->occluded >= OCCLUDE_BB) continue;
                    loopv(va->hmmtjoints)
                    {
                        gle::attrib(va->vdata[va->voffset + va->hmmtjoints[i]].pos);
                        gle::attribub(255, 255, 255, 255);
                    }
                    auto region = regioncaches.find(va);
                    if(region == regioncaches.end() || !region->second.active) continue;
                    for(const auto &marker : region->second.debugvertices)
                    {
                        const ::vertex &point = marker.first;
                        float dist = camera1->o.dist(point.basepos);
                        float fade = range > 0 ? clamp((hmmdistance - dist)/range, 0.0f, 1.0f) : float(dist <= hmmdistance);
                        gle::attrib(vec().lerp(point.basepos, point.pos, fade*hmmglobalscale));
                        if(marker.second) gle::attribub(208, 96, 255, 255);
                        else gle::attribub(255, 224, 32, 255);
                    }
                }
                gle::end();
                glPointSize(pointsize);
                if(!dtoutline) glEnable(GL_DEPTH_TEST);
                glDepthMask(GL_TRUE);
            }
        }

        float displacementmargin()
        {
            return ::hmm ? builddisplacementmargin*hmmglobalscale : 0.0f;
        }

        const mesh &lastmesh() { return inspectedmesh; }
        const statistics &laststatistics() { return inspectedstats; }

        static void listcache()
        {
            std::vector<const sourceentry *> entries;
            for(const auto &item : sourcecache)
                if(!item.second->geometry.indices.empty()) entries.push_back(item.second.get());
            std::sort(entries.begin(), entries.end(), [](const sourceentry *a, const sourceentry *b)
            {
                if(a->geometry.indices.size() != b->geometry.indices.size()) return a->geometry.indices.size() > b->geometry.indices.size();
                return a->key < b->key;
            });
            if(entries.empty())
            {
                conoutf(CON_INFO, "HMM cache: no source meshes are loaded");
                return;
            }
            static const char *const qualitynames[] = { "1/16", "1/8", "Quarter", "Half", "High" };
            for(const sourceentry *entry : entries)
            {
                const sourcemesh &geometry = entry->geometry;
                conoutf(CON_INFO, "HMM cache: %s (%dx%d), %s, threshold %.6g, budget %d, %u vertices, %u triangles, "
                        "remaining error %.6g, stopped by %s",
                        entry->resource.c_str(), entry->width, entry->height, qualitynames[entry->quality], entry->threshold,
                        entry->maxtriangles, uint(geometry.vertices.size()), uint(geometry.indices.size()/3), geometry.remainingerror,
                        stopname(entry->stoppedby));
            }
        }

        static void printprofile()
        {
            if(!lastprofilevalid)
            {
                conoutf(CON_INFO, "HMM rendering: enable hmmprofile and wait for a completed frame");
                return;
            }
            const profilesample &frame = lastprofile;
            conoutf(CON_INFO, "HMM world triangles: G-buffer %s (%s instanced, %s boundary), depth prepass %s (%s instanced, %s boundary)",
                    std::to_string(frame.maintris).c_str(), std::to_string(frame.maininstancetris).c_str(),
                    std::to_string(frame.mainboundarytris).c_str(), std::to_string(frame.depthtris).c_str(),
                    std::to_string(frame.depthinstancetris).c_str(), std::to_string(frame.depthboundarytris).c_str());
            conoutf(CON_INFO, "HMM world shadow triangles: %s (%s instanced, %s boundary), %s shadow draw calls",
                    std::to_string(frame.shadowtris).c_str(), std::to_string(frame.shadowinstancetris).c_str(),
                    std::to_string(frame.shadowboundarytris).c_str(), std::to_string(frame.shadowdraws).c_str());
            conoutf(CON_INFO, "HMM instances submitted / group-culled: G-buffer %s / %s (%s drawn flat), depth %s / %s, shadows %s / %s",
                    std::to_string(frame.maininstances).c_str(), std::to_string(frame.mainculled).c_str(), std::to_string(frame.flatinstances).c_str(),
                    std::to_string(frame.depthinstances).c_str(), std::to_string(frame.depthculled).c_str(),
                    std::to_string(frame.shadowinstances).c_str(), std::to_string(frame.shadowculled).c_str());
            conoutf(CON_INFO, "shadow updates: %d local faces/maps, %d sun cascades, local face cache %d hits / %d misses",
                    frame.localfaces, frame.cascades, frame.cachehits, frame.cachemisses);
            if(!lastgputiming)
            {
                conoutf(CON_INFO, "HMM rendering: GPU timestamps unavailable");
                return;
            }
            const uint64_t early = lastprofilens[PROFILE_EARLY_SHADOW];
            const uint64_t gbuffer = lastprofilens[PROFILE_GBUFFER];
            const uint64_t instances = lastprofilens[PROFILE_INSTANCES], boundary = lastprofilens[PROFILE_BOUNDARY];
            conoutf(CON_INFO, "GPU ms: G-buffer %.3f, shadows %.3f, deferred lighting %.3f, HMM geometry %.3f (instances %.3f, boundary %.3f)",
                    (gbuffer - min(gbuffer, early))/1e6, (lastprofilens[PROFILE_SHADOW] + early)/1e6, lastprofilens[PROFILE_LIGHTS]/1e6,
                    (instances + boundary)/1e6, instances/1e6, boundary/1e6);
            if(lastprofileincomplete) conoutf(CON_INFO, "HMM rendering: GPU timing incomplete (stage mask 0x%X)", lastprofileincomplete);
        }

        static void printallstatistics()
        {
            printstatistics(inspectedstats);
            reporthmmstatistics();
            listcache();
            printprofile();
        }

        void printstatistics(const statistics &stats)
        {
            conoutf(CON_INFO, "HMM: %dx%d, %d vertices, %d triangles, %d ms, %.3f KiB", stats.width, stats.height, stats.vertices,
                    stats.triangles, stats.generationmillis, stats.memorybytes/1024.0f);
            conoutf(CON_INFO, "HMM: error max %.8g, average %.8g; height bounds [%.8g, %.8g]; stopped by %s", stats.maxerror,
                    stats.averageerror, stats.minheight, stats.maxheight, stopname(stats.stoppedby));
            conoutf(CON_INFO, "HMM: displacement bounds [%.8g, %.8g]", stats.mindisplacement, stats.maxdisplacement);
            conoutf(CON_INFO, "HMM: repeat boundaries X=%s Y=%s", stats.seamlessx ? "compatible" : "non-seamless",
                    stats.seamlessy ? "compatible" : "non-seamless");
        }
    }
}

ICOMMAND(hmminspect, "s", (char *filename), renderer::hmm::generatefile(filename));
ICOMMAND(hmmmaterial, "i", (int *vslot), renderer::hmm::generatematerial(*vslot));
ICOMMAND(hmmstats, "", (), renderer::hmm::printallstatistics());
ICOMMAND(hmmlistcache, "", (), renderer::hmm::listcache());
ICOMMAND(hmmexport, "s", (char *filename), renderer::hmm::exportobj(filename));
ICOMMAND(hmmprofilestats, "", (), renderer::hmm::printprofile());
