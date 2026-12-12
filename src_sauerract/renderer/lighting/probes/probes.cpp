#include "../../../engine/engine.h"
#include "probes.h"
#include "../lighting.h"
#include "../baking/lightmapinternal.h"
#include "../gi/gi.h"
#include "../../raytracing/internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <unordered_set>

namespace renderer::lighting::probes
{
    namespace
    {
        constexpr int maxprobes = 65536, batchwidth = 128, batchheight = 32, accumulationbytes = 400;

        struct Cell
        {
            int x, y, z, value;
        };

        uint hash(int x, int y, int z)
        {
            return uint(x)*73856093u ^ uint(y)*19349663u ^ uint(z)*83492791u;
        }

        bool same(const Cell &a, const Cell &b)
        {
            return a.x == b.x && a.y == b.y && a.z == b.z;
        }

        struct CellHash
        {
            size_t operator()(const Cell &cell) const
            {
                return hash(cell.x, cell.y, cell.z);
            }
        };

        struct CellEqual
        {
            bool operator()(const Cell &a, const Cell &b) const
            {
                return same(a, b);
            }
        };

        struct Probe
        {
            vec4 position;
            uint coefficients[28], visibility[8];
        };

        struct Chart
        {
            vec4 uv01, uv2page, bounds;
        };

        static_assert(sizeof(Cell) == 16 && sizeof(Probe) == 160 && sizeof(Chart) == 48, "Probe shader storage layout");

        struct BufferBinding
        {
            GLuint index;
            GLint name, generic;
            GLint64 offset, size;
            bool enabled;

            BufferBinding(GLuint index, GLuint buffer, bool enabled = true) : index(index), enabled(enabled)
            {
                if(!enabled) return;
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, index, &name);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, index, &offset);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, index, &size);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, buffer);
            }

            ~BufferBinding()
            {
                if(!enabled) return;
                if(name && size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, index, name, GLintptr(offset), GLsizeiptr(size));
                else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, name);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
            }
        };

        enum State { IDLE, RUNNING, PAUSED, FINALIZING, READY, COMPLETE };
        State state = IDLE;
        uint64_t source = 0;
        bool frameactive = false, savepending = false, stagedbake = false, dirty = false;
        vec avatar(0);
        std::vector<Probe> debugpositions;
        int bounces = 0, roulette = 0, bakemode = 0;
        int spacing = 0, target = 0, offset = 0, samples = 0, gridmask = 0, trianglemask = 0, atlaspages = 0;
        size_t atlasbytes = 0, trianglebytes = 0, chartbytes = 0;
        GLuint grid = 0, volume = 0, history = 0, triangles = 0, charts = 0, atlases = 0, framebuffer = 0, raster = 0;
        GLuint samplesignal = 0, sampleframebuffer = 0;
        GLsync completion = nullptr, sweepprogress = nullptr;
        PFNGLFENCESYNCPROC fencesync = nullptr;
        PFNGLCLIENTWAITSYNCPROC pollsync = nullptr;
        PFNGLDELETESYNCPROC deletesync = nullptr;
        int signalwidth = 0, signalheight = 0, signalcount = 0;
        constexpr uint cacheversion = 2;
        constexpr size_t cacheheadersize = 40, cacherecordsize = 172, cachefootersize = 8;
        int testedcells = 0, started = 0, confirmed = 0, confirmingsweep = 0;
        uint validprobes = 0;
        const char *failure = nullptr;
        const char *status = "idle";
        std::vector<Cell> cells;
        std::vector<Probe> positions;

        struct ProbeTextures
        {
            GLuint names[2] = {};

            void cleanup()
            {
                if(names[0] || names[1]) glDeleteTextures(2, names);
                names[0] = names[1] = 0;
            }

            void attach(GLuint grid, GLuint volume, int gridtexels, int probes)
            {
                const auto texbuffer = reinterpret_cast<PFNGLTEXBUFFERPROC>(SDL_GL_GetProcAddress("glTexBuffer"));
                if(!texbuffer) return;
                GLint limit = 0, bound = 0;
                glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &limit);
                constexpr int texelsperprobe = sizeof(Probe)/(4*sizeof(uint));
                if(gridtexels > limit || (probes + 1)*texelsperprobe > limit) return;
                glGetIntegerv(GL_TEXTURE_BINDING_BUFFER, &bound);
                glGenTextures(2, names);
                if(names[0] && names[1])
                {
                    glBindTexture(GL_TEXTURE_BUFFER, names[0]);
                    texbuffer(GL_TEXTURE_BUFFER, GL_RGBA32I, grid);
                    glBindTexture(GL_TEXTURE_BUFFER, names[1]);
                    texbuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, volume);
                }
                else cleanup();
                glBindTexture(GL_TEXTURE_BUFFER, GLuint(bound));
            }
        } displaytextures;

        struct ProbeTextureBinding
        {
            GLint previous[2];
            bool enabled;

            explicit ProbeTextureBinding(const ProbeTextures &textures) : enabled(textures.names[0] != 0)
            {
                if(!enabled) return;
                loopi(2)
                {
                    glActiveTexture_(GL_TEXTURE6 + i);
                    glGetIntegerv(GL_TEXTURE_BINDING_BUFFER, &previous[i]);
                    glBindTexture(GL_TEXTURE_BUFFER, textures.names[i]);
                }
            }

            ~ProbeTextureBinding()
            {
                if(!enabled) return;
                loopi(2)
                {
                    glActiveTexture_(GL_TEXTURE6 + i);
                    glBindTexture(GL_TEXTURE_BUFFER, GLuint(previous[i]));
                }
                glActiveTexture_(GL_TEXTURE0);
            }
        };

        bool probessbosupported()
        {
            return glslversion >= 430 && hasSSBO && glBindBufferRange_ && glGetInteger64i_v_;
        }

        struct PublishedProbes
        {
            uint64_t source = 0;
            GLuint grid = 0, volume = 0;
            ProbeTextures textures;
            int mask = 0, spacing = 0, target = 0, mode = 0, testedcells = 0;
            bool savepending = false, dirty = false;
            uint valid = 0;
            std::vector<Cell> cells;
            std::vector<Probe> positions;

            void cleanup()
            {
                const GLuint buffers[] = { grid, volume };
                if(grid || volume) glDeleteBuffers_(2, buffers);
                textures.cleanup();
                *this = {};
            }
        } previous;

        void releasebake()
        {
            const GLuint buffers[] = { history, triangles, charts };
            if(history || triangles || charts) glDeleteBuffers_(3, buffers);
            if(atlases) glDeleteTextures(1, &atlases);
            if(framebuffer) glDeleteFramebuffers_(1, &framebuffer);
            if(raster) glDeleteRenderbuffers_(1, &raster);
            history = triangles = charts = atlases = framebuffer = raster = 0;
            atlaspages = trianglemask = 0;
            atlasbytes = trianglebytes = chartbytes = 0;
        }

        void releasevolume()
        {
            releasebake();
            if(completion) deletesync(completion);
            if(sweepprogress) deletesync(sweepprogress);
            completion = nullptr;
            sweepprogress = nullptr;
            const GLuint buffers[] = { grid, volume };
            if(grid || volume) glDeleteBuffers_(2, buffers);
            displaytextures.cleanup();
            grid = volume = 0;
            std::vector<Cell>().swap(cells);
            std::vector<Probe>().swap(positions);
            std::vector<Probe>().swap(debugpositions);
            if(samplesignal) glDeleteTextures(1, &samplesignal);
            if(sampleframebuffer) glDeleteFramebuffers_(1, &sampleframebuffer);
            samplesignal = sampleframebuffer = 0;
            signalwidth = signalheight = signalcount = 0;
            frameactive = savepending = false;
            dirty = false;
            validprobes = 0;
            source = 0;
            testedcells = offset = samples = gridmask = 0;
            confirmed = confirmingsweep = 0;
        }

        void requestscene()
        {
            raytracing::require(raytracing::PROBE_BAKE, state == RUNNING);
        }

        void transition(State next, const char *message)
        {
            state = next;
            status = message;
            requestscene();
        }

        void retainpublished()
        {
            if(state != COMPLETE || !volume) return;
            previous.cleanup();
            previous.source = source;
            previous.grid = grid;
            previous.volume = volume;
            previous.textures = displaytextures;
            displaytextures = {};
            previous.mask = gridmask;
            previous.spacing = spacing;
            previous.target = target;
            previous.mode = bakemode;
            previous.testedcells = testedcells;
            previous.savepending = savepending;
            previous.dirty = dirty;
            previous.valid = validprobes;
            previous.cells.swap(cells);
            previous.positions.swap(positions);
            grid = volume = 0;
        }

        void abandonbake(const char *reason)
        {
            const bool wasactive = frameactive;
            failure = reason;
            stagedbake = false;
            releasevolume();
            if(previous.volume && previous.source == baking::lightmapdisplayprobesource())
            {
                source = previous.source;
                grid = previous.grid;
                volume = previous.volume;
                displaytextures = previous.textures;
                previous.textures = {};
                gridmask = previous.mask;
                spacing = previous.spacing;
                samples = target = previous.target;
                bakemode = previous.mode;
                testedcells = previous.testedcells;
                savepending = previous.savepending;
                dirty = previous.dirty;
                validprobes = previous.valid;
                cells.swap(previous.cells);
                positions.swap(previous.positions);
                previous.grid = previous.volume = 0;
                frameactive = wasactive;
            }
            previous.cleanup();
            transition(volume ? COMPLETE : IDLE, reason);
        }

        size_t tablesize(size_t entries)
        {
            size_t size = 2;
            while(size < entries*2) size *= 2;
            return size;
        }

        bool upload(GLuint &buffer, size_t bytes, const void *data, GLenum usage)
        {
            GLint64 limit;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
            if(!bytes || bytes > size_t(limit)) return false;
            GLint previous;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
            if(!buffer) glGenBuffers_(1, &buffer);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(bytes), data, usage);
            GLint64 actual = 0;
            const auto bufferparameter = reinterpret_cast<PFNGLGETBUFFERPARAMETERI64VPROC>(SDL_GL_GetProcAddress("glGetBufferParameteri64v"));
            if(bufferparameter) bufferparameter(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &actual);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, previous);
            return actual == GLint64(bytes);
        }

        bool uploaddisplaybuffer(GLuint &buffer, size_t bytes, const void *data)
        {
            const auto bufferparameter = reinterpret_cast<PFNGLGETBUFFERPARAMETERIVPROC>(SDL_GL_GetProcAddress("glGetBufferParameteriv"));
            if(!bufferparameter || !bytes || bytes > size_t(INT_MAX)) return false;
            GLint previous = 0, actual = 0;
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previous);
            if(!buffer) glGenBuffers_(1, &buffer);
            glBindBuffer_(GL_ARRAY_BUFFER, buffer);
            glBufferData_(GL_ARRAY_BUFFER, GLsizeiptr(bytes), data, GL_STATIC_DRAW);
            bufferparameter(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &actual);
            glBindBuffer_(GL_ARRAY_BUFFER, GLuint(previous));
            return actual == GLint(bytes);
        }

        Cell cellat(const vec &position)
        {
            return { int(floorf(position.x/spacing)), int(floorf(position.y/spacing)), int(floorf(position.z/spacing)), 0 };
        }

        vec cellcenter(const Cell &cell)
        {
            return vec((cell.x + 0.5f)*spacing, (cell.y + 0.5f)*spacing, (cell.z + 0.5f)*spacing);
        }

        bool freepoint(const vec &point)
        {
            if(!insideworld(point)) return false;
            ivec origin;
            int size;
            const cube &cube = lookupcube(ivec(point), 0, origin, size);
            if(isentirelysolid(cube) || (cube.material & MAT_CLIP) == MAT_CLIP) return false;
            constexpr float clearance = 2.0f;
            loopi(6)
            {
                vec axis(0);
                axis[i/2] = i%2 ? -1.0f : 1.0f;
                if(raycube(point, axis, clearance, RAY_CLIPMAT | RAY_POLY) < clearance) return false;
            }
            return true;
        }

        void place(const baking::LightmapLayout &layout)
        {
            baking::LightmapProfile profiler(profiling::PROBE_PLACEMENT);
            std::unordered_set<Cell, CellHash, CellEqual> accepted, centers;
            const auto consider = [&](const Cell &cell, const vec &seed)
            {
                if(positions.size() >= maxprobes || accepted.count(cell)) return;
                const vec center = cellcenter(cell);
                const bool newcenter = centers.insert(cell).second;
                if(newcenter) ++testedcells;
                vec position = center;
                const vec towardcenter = vec(center).sub(seed);
                const float centerdistance = towardcenter.magnitude();
                const bool reachable = centerdistance < 0.01f ||
                                       raycube(seed, vec(towardcenter).div(centerdistance), centerdistance, RAY_CLIPMAT | RAY_POLY) >= centerdistance;
                if(!newcenter || !reachable || !freepoint(center))
                {
                    if(!same(cell, cellat(seed)) || !freepoint(seed)) return;
                    // Keep the relocation on the seed's side of any wall.
                    vec toward = vec(center).sub(seed);
                    const float distance = toward.magnitude();
                    if(distance > 0.01f)
                    {
                        toward.div(distance);
                        const float move = max(0.0f, min(0.5f*distance, raycube(seed, toward, distance, RAY_CLIPMAT | RAY_POLY) - 2.0f));
                        position = vec(seed).madd(toward, move);
                        if(!freepoint(position)) position = seed;
                    }
                    else position = seed;
                }
                accepted.insert(cell);
                cells.push_back(cell);
                Probe probe = {};
                probe.position = vec4(position, 0);
                positions.push_back(probe);
            };

            const auto seed = [&](const vec &position)
            {
                const Cell cell = cellat(position);
                consider(cell, position);
                loopi(6)
                {
                    vec candidate = position;
                    candidate[i/2] += i%2 ? -float(spacing) : float(spacing);
                    vec direction = vec(candidate).sub(position).div(float(spacing));
                    if(raycube(position, direction, float(spacing), RAY_CLIPMAT | RAY_POLY) >= spacing)
                        consider(cellat(candidate), candidate);
                }
            };

            const auto &mapentities = entities::getents();
            loopv(mapentities)
            {
                const extentity &entity = *mapentities[i];
                if((entity.type == ET_PLAYERSTART || entity.type == ET_MAPMODEL) && freepoint(entity.o)) seed(entity.o);
            }

            // Select evenly spaced existing world receivers and extend from each along its authored normal.
            const int stride = max(1, int(spacing/(max(layout.density, 1.0f)*3.0f)));
            std::unordered_set<uint64_t> surfacedirections;
            for(const baking::LightmapChart &chart : layout.charts)
            {
                if(positions.size() >= maxprobes) break;
                for(size_t i = 0; i < chart.texels; ++i)
                {
                    if(positions.size() >= maxprobes) break;
                    const auto &texel = layout.texels[chart.firsttexel + i];
                    if(i && (texel.x % stride || texel.y % stride)) continue;
                    const auto receiver = baking::lightmapreceiver(layout.triangles[texel.triangle], texel.triangle, texel.weights);
                    const vec start = vec(receiver.position).madd(receiver.geometric, 2.5f);
                    if(!insideworld(start)) continue;
                    const float step = spacing*0.5f;
                    const vec magnitude = vec(fabsf(receiver.geometric.x), fabsf(receiver.geometric.y), fabsf(receiver.geometric.z));
                    const int axis = magnitude.x > magnitude.y ? (magnitude.x > magnitude.z ? 0 : 2) : (magnitude.y > magnitude.z ? 1 : 2);
                    const uint64_t bin = 2*axis + (receiver.geometric[axis] < 0);
                    const uint64_t key = (bin << 48) | (uint64_t(start.x/step) << 32) | (uint64_t(start.y/step) << 16) | uint64_t(start.z/step);
                    if(surfacedirections.count(key) || !freepoint(start)) continue;
                    surfacedirections.insert(key);
                    const float end = min(2.0f*spacing, raycube(start, receiver.geometric, 2.0f*spacing, RAY_CLIPMAT | RAY_POLY) - 2.5f);
                    seed(start);
                    for(float distance = 0.5f*spacing; distance < end; distance += spacing)
                    {
                        const vec candidate = vec(start).madd(receiver.geometric, distance);
                        if(freepoint(candidate)) seed(candidate);
                    }
                }
            }
        }

        bool uploadvolume(const std::vector<Cell> &cells, const std::vector<Probe> &positions, GLuint &grid, GLuint &volume,
                          int &gridmask, bool bake)
        {
            std::vector<Cell> table(tablesize(cells.size()));
            gridmask = int(table.size() - 1);
            loopi(cells.size())
            {
                Cell cell = cells[i];
                uint slot = hash(cell.x, cell.y, cell.z) & gridmask;
                while(table[slot].value) slot = (slot + 1) & gridmask;
                cell.value = i + 1;
                table[slot] = cell;
            }
            std::vector<Probe> records = positions;
            Probe counter = {};
            counter.position = vec4(0, 0, 0, 0);
            records.push_back(counter);
            if(bake)
                return upload(grid, table.size()*sizeof(Cell), table.data(), GL_STATIC_DRAW) &&
                       upload(volume, records.size()*sizeof(Probe), records.data(), GL_STATIC_DRAW);
            return uploaddisplaybuffer(grid, table.size()*sizeof(Cell), table.data()) &&
                   uploaddisplaybuffer(volume, records.size()*sizeof(Probe), records.data());
        }

        bool buildlookup(const baking::LightmapLayout &layout)
        {
            using Triangle = std::array<Cell, 3>;
            std::vector<Triangle> table(tablesize(layout.triangles.size()));
            std::vector<Chart> refs;
            refs.reserve(layout.trianglecharts.size());
            trianglemask = int(table.size() - 1);

            loopi(layout.triangles.size())
            {
                const baking::LightmapTriangle &triangle = layout.triangles[i];
                if(!triangle.charts) continue;
                Triangle key;
                loopj(3)
                {
                    const vec &p = triangle.array->vdata[triangle.index[j]].pos;
                    key[j] = { int(std::nearbyint(8*p.x)), int(std::nearbyint(8*p.y)), int(std::nearbyint(8*p.z)), j };
                }
                std::sort(key.begin(), key.end(), [](const Cell &a, const Cell &b)
                {
                    return std::tie(a.x, a.y, a.z) < std::tie(b.x, b.y, b.z);
                });
                const auto vertexhash = [](const Cell &p) { return hash(p.x, p.y, p.z); };
                uint slot = (vertexhash(key[0]) ^ (31u*vertexhash(key[1])) ^ (997u*vertexhash(key[2])) ^ triangle.texture) & trianglemask;
                while(table[slot][2].value)
                {
                    const Triangle &entry = table[slot];
                    if(entry[1].value == triangle.texture && same(entry[0], key[0]) && same(entry[1], key[1]) && same(entry[2], key[2]))
                        break;
                    slot = (slot + 1) & trianglemask;
                }
                if(table[slot][2].value) continue;

                const uint begin = uint(refs.size());
                for(uint ref = triangle.firstchart; ref < triangle.firstchart + triangle.charts; ++ref)
                {
                    const auto &chart = layout.charts[layout.trianglecharts[ref]];
                    if(!baking::probebakedtexture(baking::SKY_BAKE, chart.page) || !baking::probebakedtexture(baking::INDIRECT_BAKE, chart.page))
                        continue;
                    vec2 uv[3];
                    loopj(3) uv[j] = baking::lightmapatlasuv(layout, chart, layout.projections[i].points[key[j].value]);
                    const auto &tile = chart.tile;
                    const vec2 lo = baking::lightmapatlasuv(layout, chart, { double(tile.x), double(tile.y) });
                    const vec2 hi = baking::lightmapatlasuv(layout, chart, { double(tile.x + tile.w), double(tile.y + tile.h) });
                    refs.push_back({ vec4(uv[0].x, uv[0].y, uv[1].x, uv[1].y), vec4(uv[2].x, uv[2].y, float(chart.page), 0),
                                     vec4(lo.x, lo.y, hi.x, hi.y) });
                }
                if(begin == refs.size()) continue;
                key[0].value = int(begin);
                key[1].value = triangle.texture;
                key[2].value = int(refs.size() - begin);
                table[slot] = key;
            }
            trianglebytes = table.size()*sizeof(Triangle);
            chartbytes = refs.size()*sizeof(Chart);
            return upload(triangles, trianglebytes, table.data(), GL_STATIC_DRAW) && upload(charts, chartbytes, refs.data(), GL_STATIC_DRAW);
        }

        bool copyatlases(const baking::LightmapLayout &layout)
        {
            GLint maxlayers, previous, unpack;
            glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &maxlayers);
            atlaspages = int(layout.pages.size());
            atlasbytes = size_t(atlaspages)*layout.size*layout.size*16;
            if(!glCopyImageSubData_ || atlaspages > maxlayers/2 || atlasbytes > 512ull*1024*1024) return false;
            glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &previous);
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
            glBindBuffer_(GL_PIXEL_UNPACK_BUFFER, 0);
            glGenTextures(1, &atlases);
            glBindTexture(GL_TEXTURE_2D_ARRAY, atlases);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage3D_(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA16F, layout.size, layout.size, 2*atlaspages, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
            GLint allocated = 0;
            glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, 0, GL_TEXTURE_DEPTH, &allocated);
            glBindTexture(GL_TEXTURE_2D_ARRAY, previous);
            glBindBuffer_(GL_PIXEL_UNPACK_BUFFER, unpack);
            if(allocated != 2*atlaspages) return false;
            const profiling::Scope timer(profiling::PROBE_ATLAS_COPY);
            glMemoryBarrier_(GL_TEXTURE_UPDATE_BARRIER_BIT);
            for(int signal = 0; signal < 2; ++signal) loopi(atlaspages)
            {
                const GLuint texture = baking::probebakedtexture(baking::BakeSignal(signal), i);
                if(texture)
                    glCopyImageSubData_(texture, GL_TEXTURE_2D, 0, 0, 0, 0, atlases, GL_TEXTURE_2D_ARRAY, 0, 0, 0, i + signal*atlaspages,
                                        layout.size, layout.size, 1);
            }
            return true;
        }

        bool setupraster()
        {
            GLint previous, renderbuffer;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous);
            glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
            glGenFramebuffers_(1, &framebuffer);
            glGenRenderbuffers_(1, &raster);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer);
            glBindRenderbuffer_(GL_RENDERBUFFER, raster);
            glRenderbufferStorage_(GL_RENDERBUFFER, GL_R8, batchwidth, batchheight);
            glFramebufferRenderbuffer_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, raster);
            glDrawBuffer(GL_NONE);
            const bool complete = glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            glBindRenderbuffer_(GL_RENDERBUFFER, renderbuffer);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previous);
            return complete;
        }
    }

    VARFP(giprobes, 0, 1, 1, { if(!giprobes) frameactive = false; });
    VARP(giprobesspacing, 8, 32, 256);
    VARP(giprobesamples, 16, 256, 4096);
    VARP(giprobebatchsize, 1, 65536, batchwidth*batchheight);
    VARP(giprobebakemode, 0, 0, 1);
    VARP(giprobesvisibility, 0, 1, 1);
    FVARP(giprobesintensity, 0.0f, 1.0f, 16.0f);
    VAR(giprobesdebug, 0, 0, 9);

    namespace
    {
        bool setup()
        {
            const auto &layout = baking::lightmaplayout();
            fencesync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
            pollsync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
            deletesync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
            if(!fencesync || !pollsync || !deletesync) return false;
            spacing = giprobesspacing;
            target = giprobesamples;
            bounces = baking::gibakebounces;
            roulette = baking::gibakerussianroulette;
            bakemode = giprobebakemode;
            place(layout);
            if(positions.empty() || !uploadvolume(cells, positions, grid, volume, gridmask, true) ||
               !upload(history, positions.size()*accumulationbytes, nullptr, GL_DYNAMIC_COPY) || !setupraster()) return false;
            return bakemode || (buildlookup(layout) && copyatlases(layout));
        }

        bool readprobes(std::vector<Probe> &probes)
        {
            if((state != COMPLETE && state != READY) || !volume || !glGetBufferSubData_) return false;
            GLint previous;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
            glBindBuffer_(GL_COPY_READ_BUFFER, volume);
            if(glMemoryBarrier_) glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
            probes.resize(positions.size());
            glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, probes.size()*sizeof(Probe), probes.data());
            glBindBuffer_(GL_COPY_READ_BUFFER, previous);
            return true;
        }

        uint64_t probecachechecksum(const std::vector<Cell> &locations, const std::vector<Probe> &probes)
        {
            uint64_t hash = 14695981039346656037ull;
            const auto append = [&](const auto &value)
            {
                const auto little = lilswap(value);
                const auto *bytes = reinterpret_cast<const uchar *>(&little);
                for(size_t i = 0; i < sizeof(little); ++i) hash = (hash ^ bytes[i])*1099511628211ull;
            };
            for(size_t i = 0; i < probes.size(); ++i)
            {
                append(locations[i].x);
                append(locations[i].y);
                append(locations[i].z);
                for(float value : probes[i].position.v) append(value);
                for(uint value : probes[i].coefficients) append(value);
                for(uint value : probes[i].visibility) append(value);
            }
            return hash;
        }

        bool writecache(stream &file, uint64_t key, const std::vector<Probe> &records)
        {
            bool ok = file.write("SAPROBES", 8) == 8 && file.putlil(cacheversion) && file.putlil(baking::lightmapsidecarcrc()) &&
                      file.putlil(uint(key)) && file.putlil(uint(key >> 32)) && file.putlil(uint(spacing)) &&
                      file.putlil(uint(target)) && file.putlil(uint(bakemode)) && file.putlil(uint(records.size()));
            for(size_t i = 0; i < records.size() && ok; ++i)
            {
                const Cell &cell = cells[i];
                const Probe &probe = records[i];
                ok = file.putlil(cell.x) && file.putlil(cell.y) && file.putlil(cell.z);
                for(float value : probe.position.v) ok = ok && file.putlil(value);
                for(uint value : probe.coefficients) ok = ok && file.putlil(value);
                for(uint value : probe.visibility) ok = ok && file.putlil(value);
            }
            const uint64_t checksum = probecachechecksum(cells, records);
            return ok && file.putlil(uint(checksum)) && file.putlil(uint(checksum >> 32));
        }

        bool savecache()
        {
            string name, temporary;
            std::vector<Probe> records;
            const uint64_t key = baking::lightmapcachekey();
            if(!key || source != baking::lightmapdisplayprobesource() || !baking::lightmapsidecarpath(name, "probes") || !readprobes(records))
                return false;
            formatstring(temporary, "%s.%llu.tmp", name, (unsigned long long)SDL_GetPerformanceCounter());
            std::unique_ptr<stream> file(openfile(temporary, "wb"));
            if(!file) return false;
            bool ok = writecache(*file, key, records) && file->flush();
            file.reset();
            string src, dst;
            copystring(src, findfile(temporary, "wb"));
            copystring(dst, findfile(name, "wb"));
            if(ok)
            {
#ifdef WIN32
                ok = MoveFileExA(src, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
                ok = rename(src, dst) == 0;
#endif
            }
            if(!ok) remove(src);
            return ok;
        }

        bool readcache(stream *file, stream::offset bytes)
        {
            const uint64_t current = baking::lightmapdisplayprobesource();
            if(!current || !baking::bakedlightmapsupported()) return false;
            char magic[8];
            if(file->read(magic, sizeof(magic)) != sizeof(magic) || memcmp(magic, "SAPROBES", 8) ||
               file->getlil<uint>() != cacheversion || !file->getlil<uint>()) return false;
            const uint64_t low = file->getlil<uint>(), high = file->getlil<uint>();
            const uint cachedspacing = file->getlil<uint>(), cachedsamples = file->getlil<uint>(), mode = file->getlil<uint>();
            const uint count = file->getlil<uint>();
            if(!count || count > maxprobes || cachedspacing < 8 || cachedspacing > 256 || mode > 1 ||
               cachedsamples < 16 || cachedsamples > 4096 ||
               bytes != stream::offset(cacheheadersize + count*cacherecordsize + cachefootersize) ||
               (low | (high << 32)) == 0 || (low | (high << 32)) != baking::lightmapcachekey()) return false;

            std::vector<Cell> loadedcells(count);
            std::vector<Probe> loadedprobes(count);
            std::unordered_set<Cell, CellHash, CellEqual> unique;
            uint valid = 0;
            loopi(count)
            {
                Cell &cell = loadedcells[i];
                Probe &probe = loadedprobes[i];
                cell = { file->getlil<int>(), file->getlil<int>(), file->getlil<int>(), 0 };
                for(float &value : probe.position.v)
                {
                    uint bits = file->getlil<uint>();
                    if((bits & 0x7f800000u) == 0x7f800000u) return false;
                    memcpy(&value, &bits, sizeof(value));
                }
                for(uint &value : probe.coefficients) value = file->getlil<uint>();
                for(uint &value : probe.visibility) value = file->getlil<uint>();
                valid += probe.position.w > 0;
                const vec position(probe.position.x, probe.position.y, probe.position.z);
                if(!insideworld(position) || (probe.position.w != 1 && probe.position.w != -1) ||
                   !same(cell, { int(position.x/cachedspacing), int(position.y/cachedspacing), int(position.z/cachedspacing), 0 }) ||
                   !unique.insert(cell).second) return false;
            }

            const uint64_t checksumlo = file->getlil<uint>(), checksumhi = file->getlil<uint>();
            if(!valid || (checksumlo | (checksumhi << 32)) != probecachechecksum(loadedcells, loadedprobes)) return false;
            GLuint newgrid = 0, newvolume = 0;
            int newmask;
            if(!uploadvolume(loadedcells, loadedprobes, newgrid, newvolume, newmask, false))
            {
                const GLuint buffers[] = { newgrid, newvolume };
                glDeleteBuffers_(2, buffers);
                return false;
            }
            ProbeTextures newtextures;
            newtextures.attach(newgrid, newvolume, newmask + 1, int(loadedprobes.size()));
            if(!newtextures.names[0] && !probessbosupported())
            {
                const GLuint buffers[] = { newgrid, newvolume };
                glDeleteBuffers_(2, buffers);
                return false;
            }
            releasevolume();
            previous.cleanup();
            displaytextures = newtextures;
            cells.swap(loadedcells);
            positions.swap(loadedprobes);
            grid = newgrid;
            volume = newvolume;
            gridmask = newmask;
            spacing = cachedspacing;
            bakemode = mode;
            samples = target = cachedsamples;
            testedcells = count;
            source = current;
            validprobes = valid;
            dirty = baking::lightmapdisplaydirty();
            transition(COMPLETE, "loaded");
            return true;
        }

        bool loadcache()
        {
            string name;
            if(!baking::lightmapsidecarpath(name, "probes")) return false;
            std::unique_ptr<stream> file(openfile(name, "rb"));
            return file && readcache(file.get(), file->size());
        }

        const ProbeTextures &probeframeviews()
        {
            return state == COMPLETE ? displaytextures : previous.textures;
        }

        Shader *sampleshader(bool multisampled)
        {
            if(multisampled && !hasMSS) return nullptr;
            const int textured = probeframeviews().names[0] != 0;
            if(!textured && !probessbosupported()) return nullptr;
            defformatstring(name, "baked_probe_signal_%d_%d_%d", multisampled, gdepthformat, textured);
            return generateshader(name, "exec sauerract/config/glsl/lighting/probes/sample.cfg; probesignalshader %s %d %d",
                                  name, multisampled, textured);
        }
    }

    void cleanup()
    {
        previous.cleanup();
        releasevolume();
        failure = nullptr;
        stagedbake = false;
        transition(IDLE, "idle");
    }

    void layoutchanged()
    {
        if(bakerunning()) abandonbake("scene changed");
    }

    void markdirty()
    {
        dirty |= state == COMPLETE && volume;
        previous.dirty |= previous.volume != 0;
    }

    bool bakerunning()
    {
        return state == RUNNING || state == PAUSED || state == FINALIZING || state == READY;
    }

    void startbake(bool staged)
    {
        if(bakerunning()) return;
        const bool wasactive = frameactive;
        retainpublished();
        releasevolume();
        frameactive = wasactive && previous.volume;
        failure = nullptr;
        stagedbake = staged;
        started = totalmillis;
        transition(RUNNING, "running");
    }

    bool bakeready()
    {
        return state == READY;
    }

    const char *bakeerror()
    {
        return failure;
    }

    void cancelbake()
    {
        if(bakerunning()) abandonbake("cancelled");
    }

    void publishbake()
    {
        if(state != READY) return;
        previous.cleanup();
        stagedbake = false;
        transition(COMPLETE, "complete");
        beginview();
    }

    bool canwritebake(unsigned long long revision)
    {
        return (state == COMPLETE || state == READY) && volume && source == revision;
    }

    unsigned int writebake(stream &file, unsigned long long revision, unsigned long long key)
    {
        std::vector<Probe> records;
        if(!canwritebake(revision) || !readprobes(records) || !writecache(file, key, records)) return 0;
        return uint(cacheheadersize + records.size()*cacherecordsize + cachefootersize);
    }

    bool loadembeddedbake(stream &file, unsigned int bytes)
    {
        if(!readcache(&file, bytes)) return false;
        conoutf("Loaded %u baked probes from the paired lighting file.", uint(positions.size()));
        return true;
    }

    const char *hudstatus(char *line, int length, bool waiting)
    {
        const uint64_t display = baking::lightmapdisplayprobesource();
        const bool current = state == COMPLETE && volume && source == display;
        const bool retained = previous.volume && previous.source == display;
        const char *usingprevious = current || retained ? " (using previous bake)" : "";
        if(waiting) nformatstring(line, length, "Probes  |  Waiting%s", usingprevious);
        else if(state == READY)
            nformatstring(line, length, "Probes  |  Ready to save (%u/%u usable)%s", validprobes, uint(positions.size()), usingprevious);
        else if(state == FINALIZING)
            nformatstring(line, length, "Probes  |  Finishing GPU work  |  %u probes%s", uint(positions.size()), usingprevious);
        else if(state == RUNNING || state == PAUSED)
        {
            if(positions.empty()) nformatstring(line, length, "Probes  |  %s%s", state == PAUSED ? "Paused" : "Waiting", usingprevious);
            else nformatstring(line, length, "Probes  |  %s  |  %u pending  |  %d/%d samples confirmed per probe  |  %ds%s",
                               state == PAUSED ? "Paused" : "Baking", uint(positions.size()), confirmed, target,
                               max(0, totalmillis - started)/1000, usingprevious);
        }
        else if(current)
            nformatstring(line, length, "Probes  |  %s (%u/%u usable)%s", dirty ? "Dirty" : "Baked", validprobes, uint(positions.size()),
                          dirty ? " (using previous bake)" : "");
        else copystring(line, "Probes  |  Not baked", length);
        return !waiting && (state == RUNNING || state == PAUSED) && strcmp(status, "running") ? status : nullptr;
    }

    bool active()
    {
        return frameactive && !drawtex && !(editmode && fullbright);
    }

    void resavesidecar()
    {
        if(state == COMPLETE) savepending = true;
    }

    bool loadsavedprobes()
    {
        if(state == COMPLETE && volume && source == baking::lightmapdisplayprobesource()) return true;
        if(!loadcache()) return false;
        conoutf("Loaded %u baked probes from the map sidecar.", uint(positions.size()));
        return true;
    }

    void beginview()
    {
        frameactive = false;
        const uint64_t display = baking::lightmapdisplayprobesource();
        const bool available = state == COMPLETE ? volume && source == display : previous.volume && previous.source == display;
        if(!giprobes || !available) return;
        Shader *shader = sampleshader(msaasamples != 0);
        if(!shader || shader == nullshader) return;
        GLint combined = 0;
        const bool separate = msaasamples || baking::lightmapworldprobefallback() || maxdrawbufs < 5;
        if(separate) glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined);
        frameactive = !separate || combined > SIGNAL_UNIT;
    }

    bool bakingactive()
    {
        return state == RUNNING && baking::lightmapprobesource() && baking::lightmapprobeinputsready();
    }

    void update(bool lightsready, bool requestedlights)
    {
        if(state == IDLE || drawtex) return;
        const uint64_t current = state == COMPLETE ? baking::lightmapdisplayprobesource() : baking::lightmapprobesource();
        if(source && source != current) abandonbake("source lightmaps changed");
        if(state == COMPLETE && savepending && baking::lightmapcachekey())
        {
            savepending = false;
            if(savecache())
            {
                if(!dirty) baking::refreshpairedprobeoutput();
                conoutf("Saved baked probes beside the map's GI lightmaps.");
            }
            else conoutf(CON_ERROR, "Could not save baked probes. Use saveprobes to retry.");
        }
        if(sweepprogress)
        {
            const GLenum ready = pollsync(sweepprogress, 0, 0);
            if(ready != GL_TIMEOUT_EXPIRED)
            {
                if(ready != GL_WAIT_FAILED) confirmed = confirmingsweep;
                deletesync(sweepprogress);
                sweepprogress = nullptr;
            }
        }
        if(state == FINALIZING)
        {
            const GLenum ready = pollsync(completion, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if(ready == GL_TIMEOUT_EXPIRED) return;
            deletesync(completion);
            completion = nullptr;
            if(sweepprogress) deletesync(sweepprogress);
            sweepprogress = nullptr;
            releasebake();
            uint valid = 0;
            if(ready != GL_WAIT_FAILED)
            {
                GLint previous;
                glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                glBindBuffer_(GL_COPY_READ_BUFFER, volume);
                const size_t counter = positions.size()*sizeof(Probe) + offsetof(Probe, visibility);
                glGetBufferSubData_(GL_COPY_READ_BUFFER, GLintptr(counter), sizeof(valid), &valid);
                glBindBuffer_(GL_COPY_READ_BUFFER, previous);
            }
            if(!valid)
            {
                abandonbake(ready == GL_WAIT_FAILED ? "could not confirm the finished bake" : "no usable probes");
                return;
            }
            displaytextures.attach(grid, volume, gridmask + 1, int(positions.size()));
            if(!displaytextures.names[0] && !probessbosupported())
            {
                abandonbake("could not allocate the probe sampling textures");
                return;
            }
            validprobes = valid;
            transition(READY, "complete");
            if(!stagedbake)
            {
                publishbake();
                savepending = true;
            }
            conoutf("Baked %u probes at %d samples per probe (%u valid).", uint(positions.size()), target, valid);
            return;
        }
        if(state != RUNNING) return;
        if(!current || (!source && !baking::lightmapprobeinputsready()))
        {
            status = "waiting for completed sky and GI lightmaps";
            return;
        }
        if(glslversion < 430 || maxdrawbufs < 5 || !hasAFBO || !hasTF || !glGetBufferSubData_)
        {
            abandonbake("requires OpenGL 4.3 and the receiver G-buffer");
            return;
        }
        if(!lightsready)
        {
            if(stagedbake && requestedlights) abandonbake("could not prepare bake light storage");
            else status = "waiting for bake light storage";
            return;
        }
        if(!source)
        {
            source = current;
            if(!setup())
            {
                abandonbake("could not allocate the probe volume or source lookup");
                return;
            }
        }
        bool pending;
        if(const char *reason = gi::renderprobebaketrace(bakemode == 0, lightstorage(), pending))
        {
            if(stagedbake && !pending) abandonbake(reason);
            else status = reason;
        }
        else if(state == RUNNING) status = "running";
    }

    void batch()
    {
        const int count = min(giprobebatchsize, int(positions.size()) - offset);
        const int perprobe = min(4, target - samples);
        const BufferBinding accumulation(3, history), result(4, volume), lookup(5, triangles), chartdata(6, charts);
        GLint texture = 0, sampler = 0;
        if(atlases)
        {
            glActiveTexture_(GL_TEXTURE0 + 22);
            glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &texture);
            glGetIntegeri_v_(GL_SAMPLER_BINDING, 22, &sampler);
            glBindSampler_(22, 0);
            glBindTexture(GL_TEXTURE_2D_ARRAY, atlases);
        }
        glActiveTexture_(GL_TEXTURE0);
        LOCALPARAMI(probeBatch, offset, count, samples, perprobe);
        LOCALPARAMI(probeBakeSettings, target, bounces, roulette);
        LOCALPARAMI(probeTriangleMask, trianglemask);
        LOCALPARAMI(probeAtlasPages, atlaspages);
        LOCALPARAMF(probeTransport, float(spacing), gibakeskyintensity());
        LOCALPARAMI(probeCount, int(positions.size()));
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer);
        glViewport(0, 0, batchwidth, (count + batchwidth - 1)/batchwidth);
        {
            profiling::Scope timer(profiling::PROBE_BAKE_TRACE);
            screenquad();
        }
        glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
        if(atlases)
        {
            glActiveTexture_(GL_TEXTURE0 + 22);
            glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
            glBindSampler_(22, sampler);
            glActiveTexture_(GL_TEXTURE0);
        }
        offset += count;
        if(offset < int(positions.size())) return;
        offset = 0;
        samples += perprobe;
        if(samples < target)
        {
            if(!sweepprogress)
            {
                sweepprogress = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                confirmingsweep = samples;
            }
            return;
        }
        glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
        completion = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if(completion) transition(FINALIZING, "finishing GPU work");
        else abandonbake("could not confirm the finished bake");
    }

    unsigned int rendersignal(const OpaqueInputs &inputs, int samples, bool world, GLuint atlas)
    {
        if(!active() || (!inputs.shadowoffset && !world)) return 0;
        const GLenum target = samples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
        const GLenum binding = samples ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_RECTANGLE;
        GLint framebuffer, active, viewport[4], textures[3], samplers[3];
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glGetIntegerv(GL_VIEWPORT, viewport);
        loopi(3)
        {
            glActiveTexture_(GL_TEXTURE2 + i);
            glGetIntegerv(binding, &textures[i]);
            glGetIntegeri_v_(GL_SAMPLER_BINDING, 2 + i, &samplers[i]);
            glBindSampler_(2 + i, 0);
        }
        if(samplesignal && bool(signalcount) != bool(samples))
        {
            glDeleteTextures(1, &samplesignal);
            samplesignal = 0;
            signalwidth = signalheight = 0;
        }
        if(!samplesignal) glGenTextures(1, &samplesignal);
        if(!sampleframebuffer) glGenFramebuffers_(1, &sampleframebuffer);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, sampleframebuffer);
        if(signalwidth != vieww || signalheight != viewh || signalcount != samples)
        {
            glBindTexture(target, samplesignal);
            if(samples) glTexImage2DMultisample_(target, samples, GL_RGBA16F, vieww, viewh, GL_TRUE);
            else
            {
                glTexImage2D(target, 0, GL_RGBA16F, vieww, viewh, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
                glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            }
            glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, samplesignal, 0);
            if(glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                signalwidth = vieww;
                signalheight = viewh;
                signalcount = samples;
            }
        }
        const bool available = signalwidth == vieww && signalheight == viewh && signalcount == samples;
        if(available)
        {
            const GLenum tests[] = { GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_BLEND,
                                     GL_SAMPLE_MASK, GL_SAMPLE_ALPHA_TO_COVERAGE };
            constexpr size_t testcount = sizeof(tests)/sizeof(*tests);
            GLboolean enabled[testcount];
            loopi(testcount)
            {
                enabled[i] = glIsEnabled(tests[i]);
                if(enabled[i]) glDisable(tests[i]);
            }
            GLfloat clear[4];
            glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            glClearColor(clear[0], clear[1], clear[2], clear[3]);
            glViewport(0, 0, vieww, viewh);
            glActiveTexture_(GL_TEXTURE2);
            glBindTexture(target, inputs.depth);
            glActiveTexture_(GL_TEXTURE3);
            glBindTexture(target, inputs.normal);
            GLint bakedbinding = 0, bakedsampler = 0;
            if(world && atlas)
            {
                glActiveTexture_(GL_TEXTURE5);
                glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &bakedbinding);
                glGetIntegeri_v_(GL_SAMPLER_BINDING, 5, &bakedsampler);
                glBindTexture(GL_TEXTURE_RECTANGLE, atlas);
                glBindSampler_(5, 0);
            }
            drawsignal(inputs, samples, world, world && atlas);
            if(world && atlas)
            {
                glActiveTexture_(GL_TEXTURE5);
                glBindTexture(GL_TEXTURE_RECTANGLE, bakedbinding);
                glBindSampler_(5, bakedsampler);
            }
            loopi(testcount) if(enabled[i]) glEnable(tests[i]);
        }
        loopi(3)
        {
            glActiveTexture_(GL_TEXTURE2 + i);
            glBindTexture(target, textures[i]);
            glBindSampler_(2 + i, samplers[i]);
        }
        glActiveTexture_(active);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer);
        return available ? samplesignal : 0;
    }

    void drawsignal(const OpaqueInputs &inputs, int samples, bool world, bool atlas)
    {
        if(!active() || (!inputs.shadowoffset && !world)) return;
        Shader *shader = sampleshader(samples != 0);
        if(!shader || shader == nullshader) return;
        const bool retained = state != COMPLETE;
        const ProbeTextures &views = probeframeviews();
        const bool ssbo = !views.names[0];
        const ProbeTextureBinding texturebinding(views);
        const BufferBinding cellbinding(3, retained ? previous.grid : grid, ssbo), probebinding(4, retained ? previous.volume : volume, ssbo);
        glActiveTexture_(GL_TEXTURE4);
        glBindTexture(samples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE, inputs.shadowoffset);
        shader->set();
        LOCALPARAMI(probeSettings, retained ? previous.mask : gridmask, retained ? previous.spacing : spacing, giprobesvisibility,
                    giprobesdebug <= 7 ? giprobesdebug : 0);
        LOCALPARAMF(probeIntensity, giprobesintensity*baking::skybakeintensity, giprobesintensity*baking::gibakeintensity);
        LOCALPARAM(probeAvatar, avatar);
        LOCALPARAMI(probeReceivers, inputs.shadowoffset != 0, world, atlas);
        const profiling::Scope timer(profiling::PROBE_LOOKUP);
        screenquad();
        glActiveTexture_(GL_TEXTURE0);
    }

    void setavatar(const vec &position)
    {
        avatar = position;
    }

    void drawdebug()
    {
        if(drawtex || !giprobesdebug || positions.empty()) return;
        if(giprobesdebug >= 8)
        {
            if(state != COMPLETE || !probessbosupported() || !glDrawArraysInstanced_) return;
            Shader *shader = generateshader("baked_probe_glyph", "exec sauerract/config/glsl/lighting/probes/sample.cfg; "
                                            "exec sauerract/config/glsl/lighting/probes/debug.cfg; probedebugshader baked_probe_glyph");
            if(!shader || shader == nullshader) return;
            const BufferBinding binding(4, volume);
            GLint previous;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, msaalight ? mshdrfbo : hdrfbo);
            const GLboolean cull = glIsEnabled(GL_CULL_FACE);
            if(cull) glDisable(GL_CULL_FACE);
            shader->set();
            LOCALPARAMF(probeGlyph, min(4.0f, spacing*0.1f), 5.0f*spacing);
            LOCALPARAMI(probeGlyphSignal, giprobesdebug - 8);
            LOCALPARAMF(probeGlyphIntensity, giprobesintensity*(giprobesdebug == 8 ? baking::skybakeintensity : baking::gibakeintensity));
            glDrawArraysInstanced_(GL_TRIANGLES, 0, 8*4*6, GLsizei(positions.size()));
            if(cull) glEnable(GL_CULL_FACE);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previous);
            return;
        }
        if(giprobesdebug > 2) return;
        if(giprobesdebug == 2 && state == COMPLETE && debugpositions.empty()) readprobes(debugpositions);
        const auto &points = debugpositions.empty() ? positions : debugpositions;
        GLint previous;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, msaalight ? mshdrfbo : hdrfbo);
        GLboolean depthwrite;
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
        glDepthMask(GL_FALSE);
        ldrnotextureshader->set();
        gle::defvertex();
        const auto cross = [](const vec &center, float radius)
        {
            loopi(3)
            {
                vec axis(0);
                axis[i] = radius;
                gle::attrib(vec(center).sub(axis));
                gle::attrib(vec(center).add(axis));
            }
        };
        loopi(3)
        {
            if(i == 0) gle::colorf(0.1f, 0.8f, 1.0f);
            else if(i == 1) gle::colorf(0.25f, 1.0f, 0.2f);
            else gle::colorf(1.0f, 0.35f, 0.1f);
            gle::begin(GL_LINES);
            loopj(points.size())
            {
                const vec center = cellcenter(cells[j]);
                const vec actual(points[j].position.x, points[j].position.y, points[j].position.z);
                if(i == 0) cross(center, 1.3f);
                else if(i == 1 && giprobesdebug == 2 && points[j].position.w >= 0.0f) cross(actual, 1.8f);
                else if(i == 2)
                {
                    if(points[j].position.w < 0.0f) cross(actual, 2.5f);
                    if(center != actual)
                    {
                        gle::attrib(center);
                        gle::attrib(actual);
                    }
                }
            }
            xtraverts += gle::end();
            if(giprobesdebug == 1) break;
        }
        glDepthMask(depthwrite);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previous);
    }

    ICOMMAND(bakeprobes, "", (),
    {
        if(baking::fullbakeactive() || bakerunning()) conoutf("A lighting bake is already in progress.");
        else startbake(false);
    });
    ICOMMAND(pauseprobebake, "", (), { if(state == RUNNING) transition(PAUSED, "paused"); });
    ICOMMAND(resumeprobebake, "", (), { if(state == PAUSED) transition(RUNNING, "running"); });
    ICOMMAND(cancelprobebake, "", (), cancelbake());
    ICOMMAND(clearprobes, "", (), { if(!baking::fullbakeactive()) cleanup(); });
    ICOMMAND(saveprobes, "", (),
    {
        if(!baking::lightmapsidecarcrc()) conoutf("Save the map before writing its probe sidecar.");
        else if(state != COMPLETE) conoutf("Finish baking probes before saving.");
        else
        {
            savepending = true;
            if(!baking::lightmapcachekey()) conoutf("Probe save queued until the paired lightmaps are saved.");
        }
    });
    ICOMMAND(loadprobes, "", (),
    {
        if(!baking::fullbakeactive() && !bakerunning())
            conoutf(loadcache() ? "Loaded baked probes." : "No compatible probe cache for the current lightmaps.");
    });
    ICOMMAND(probebakestatus, "", (),
    {
        conoutf("Probes %s: %u allocated, %d octree cells considered, spacing %d, %d/%d samples per sweep, %d probes in current sweep",
                status, uint(positions.size()), testedcells, spacing, samples, target, offset);
        const size_t gpu = (volume ? (positions.size() + 1)*sizeof(Probe) : 0) + (grid ? (gridmask + 1)*sizeof(Cell) : 0) +
                           (history ? positions.size()*accumulationbytes : 0) + atlasbytes + trianglebytes + chartbytes;
        const size_t screen = size_t(signalwidth)*signalheight*signalcount*8;
        const size_t cache = state == COMPLETE ? cacheheadersize + positions.size()*cacherecordsize + cachefootersize : 0;
        conoutf("Probe payload: %llu GPU bytes, %llu MSAA signal bytes, %llu CPU bytes, %llu cache bytes",
                (unsigned long long)gpu, (unsigned long long)screen,
                (unsigned long long)(cells.capacity()*sizeof(Cell) + (positions.capacity() + debugpositions.capacity())*sizeof(Probe)),
                (unsigned long long)cache);
        if(giprobes)
        {
            const bool worldbaked = baking::lightmapbakepreviewactive() || baking::lightmapautomaticdisplay();
            conoutf(active() ? "Baked model probes active" : worldbaked ? "Baked world lighting active" : "Legacy ambient lighting selected");
        }
        std::vector<Probe> result;
        if(readprobes(result))
        {
            uint valid = 0;
            uint64_t lookup = 0;
            uint64_t fallback = 0;
            uint64_t secondary = 0;
            for(const Probe &probe : result)
            {
                valid += probe.position.w > 0;
                secondary += probe.coefficients[27];
                lookup += probe.visibility[6];
                fallback += probe.visibility[7];
            }
            conoutf("Probes: %u valid, %u invalid, %llu primary rays, %llu additional queries, %llu atlas hits, %llu path fallback hits", valid,
                    uint(result.size()) - valid, (unsigned long long)(result.size()*target),
                    (unsigned long long)secondary, (unsigned long long)lookup, (unsigned long long)fallback);
            if(lookup || fallback) conoutf("Lightmap lookup success on geometry hits: %.1f%%", 100.0*lookup/(lookup + fallback));
        }
    });
}
