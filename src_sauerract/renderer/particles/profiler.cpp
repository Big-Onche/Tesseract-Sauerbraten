#include "../../engine/engine.h"
#include "particles.h"

#include <algorithm>
#include <deque>

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        namespace detail
        {
            bool profilecollecting = false;
            bool profileisolationactive = false;
        }

        namespace
        {
            enum { QUERY_SETS = 6, BASIC_SCOPES = 128, MAX_SCOPES = 1024, MAX_CAPTURE = 10000 };
            enum Memory { MEM_POOL, MEM_LISTS, MEM_EMISSION, MEM_DEFINITIONS, MEM_CURVES, MEM_COLLISION, MEM_SHADOW,
                          MEM_OIT, MEM_DISTORTION, MEM_TRAILS, MEM_INDIRECT, MEM_OTHER, MEM_PROFILER, NUM_MEMORY };

            const char *const gpulabels[] =
            {
                "Update", "  Emission upload", "  GPU spawn", "  Simulation dispatch setup", "  Simulation / collisions / recycling / culling",
                "  Indirect commands / binning", "  Batch scatter", "  Depth sort", "  Trail list preparation", "Light tile upload",
                "  Shadow texture masks", "Optical shadows", "  Light-space culling", "  Directional shadows",
                "  Local shadows", "  Shadow filtering",
                "Transparency", "  Depth preparation", "  Billboards (lighting / deformation inline)", "    Alpha", "    Additive",
                "    Multiplicative", "  Trails", "    Trail draws", "  OIT resolve / upsampling / HDR blend",
                "Distortion accumulation", "  Distortion draws",
                "Distortion reconstruction", "HDR refraction resolve"
            };
            const char *const gpucolumns[] =
            {
                "update", "emission_upload", "spawn", "simulation_setup", "simulation_collision_recycle_cull",
                "indirect_commands_binning", "batch_scatter", "sort", "trail_list", "light_upload", "shadow_masks", "shadows", "shadow_cull",
                "sun_shadows", "local_shadows", "shadow_filter", "transparency", "depth", "billboards", "alpha", "additive",
                "multiply", "trails", "trail_draw", "resolve_upsample_hdr", "distortion_accum", "distortion_draw",
                "distortion_reconstruct", "refraction_resolve"
            };
            const char *const cpulabels[] =
                { "Legacy API", "Emitters", "Queue", "Definitions", "Simulation submission", "Render submission", "Profiler" };
            const char *const memorylabels[] =
            {
                "Pool", "Alive/dead lists", "Emission", "Definitions", "Lifetime curves", "Collision BVH (shared)", "Optical shadows",
                "Transparency", "Distortion", "Trails", "Indirect and sort commands", "Other particle buffers", "Profiler census/staging"
            };
            static_assert(sizeof(gpulabels)/sizeof(gpulabels[0]) == PROFILE_GPU_COUNT &&
                          sizeof(gpucolumns)/sizeof(gpucolumns[0]) == PROFILE_GPU_COUNT, "Missing particle timing labels");

            struct Scope
            {
                int pass, material, parent;
            };

            struct Frame
            {
                int number, generation, time, level, effects;
                int width, height, fullwidth, fullheight, mode, dispatches;
                int shadowprojections, shadowres, shadowslices, shadowquality, requestedshadowres, requestedshadowslices;
                int lighting, deformation, oit, distortion, samples;
                int capacity;
                uint64_t bytes, requested;
                float scale;
                bool isolated, gpuvalid, countervalid;
                double totalgpu, totalcpu, inc[PROFILE_GPU_COUNT], exc[PROFILE_GPU_COUNT], cpu[PROFILE_CPU_COUNT];
                double material[MAX_MATERIALS], rendergpu;
                uint32_t passes;
                uint16_t batches[MAX_MATERIALS];
                char isolationname[64];
                uint64_t materialmask;
                PoolStats stats;
            };

            struct QuerySet
            {
                GLuint queries[2*MAX_SCOPES];
                Scope scopes[MAX_SCOPES];
                Frame frame;
                int allocated, used, parent, last;
                bool pending, overflow;
            };

            struct Summary
            {
                double latest, mean, low, high, p95;
                int count;
            };

            struct EffectRow
            {
                ProfileEffectCounts counts;
                double requestRate;
                int instances;
            };

            static QuerySet querysets[QUERY_SETS];
            static QuerySet *recording = NULL;
            static Frame frame = {};
            static std::deque<Frame> gpuhistory, cpuhistory;
            static std::vector<Frame> capture;
            static EffectRow effects[PROFILE_EFFECT_COUNT];
            static int generation = 1, captureleft, capturestart, effectsframe, counterfloor, lastcounterrequest = -2000;
            static int lastrefresh = -2000, lastcensusrequest = -2000, statstime, skipped, nextset, page, effectoffset;
            static bool checktimestamps = true, timestamps, censusattempted, censussampled, countersvalid, environmentallocated;
            static GLuint censusprogram, censusbuffer;
            static Uint64 frequency, cputicks[PROFILE_CPU_COUNT];
            static uint64_t requests[PROFILE_EFFECT_COUNT], sampledrequests[PROFILE_EFFECT_COUNT], previousrequests[PROFILE_EFFECT_COUNT];
            static uint64_t requested, previousrequested;
            static int sampledinstances[MAX_EMITTERS];
            static int previoustime;
            static int64_t spawned = -1, destroyed = -1;
            static Frame counterframe;
            static PoolStats counters;
            static std::string filter, isolation;
            static uint32_t isolationmask[4];
            static uint64_t memory[NUM_MEMORY];
            static Summary gputotal, cputotal, passinc[PROFILE_GPU_COUNT], passexc[PROFILE_GPU_COUNT], cpusummary[PROFILE_CPU_COUNT];
            static double passshare[PROFILE_GPU_COUNT];
            static const Frame emptyframe = {};
            static Frame displaygpu, displaycpu;
            static int displayframe;

            double milliseconds(Uint64 ticks)
            {
                return double(ticks)*1000.0/double(frequency);
            }

            void pushhistory(std::deque<Frame> &history, const Frame &entry)
            {
                auto pos = std::upper_bound(history.begin(), history.end(), entry.number, [](int number, const Frame &f)
                {
                    return number < f.number;
                });
                history.insert(pos, entry);
                while(int(history.size()) > gpuparticlesprofilehistory) history.pop_front();
            }

            Frame *captured(int number)
            {
                auto it = std::lower_bound(capture.begin(), capture.end(), number, [](const Frame &entry, int number)
                {
                    return entry.number < number;
                });
                return it != capture.end() && it->number == number ? &*it : NULL;
            }

            void copystats(Frame &out, const Frame &from)
            {
                out.stats = from.stats;
                out.countervalid = from.countervalid;
            }

            void copygpu(Frame &out, const Frame &from)
            {
                out.totalgpu = from.totalgpu;
                out.gpuvalid = from.gpuvalid;
                out.passes = from.passes;
                memcpy(out.inc, from.inc, sizeof(out.inc));
                memcpy(out.exc, from.exc, sizeof(out.exc));
            }

            void pollqueries()
            {
                for(;;)
                {
                    QuerySet *oldest = NULL;
                    for(QuerySet &set : querysets)
                        if(set.pending && (!oldest || set.frame.number < oldest->frame.number)) oldest = &set;
                    if(!oldest) return;
                    QuerySet &set = *oldest;
                    GLint available = GL_FALSE;
                    glGetQueryObjectiv_(set.queries[2*set.last + 1], GL_QUERY_RESULT_AVAILABLE, &available);
                    if(!available) return;

                    // Timestamp query completion is ordered, so the final timestamp also gates every earlier pair.
                    set.pending = false;
                    if(set.overflow) continue;
                    Frame &result = set.frame;
                    GLuint64EXT elapsed[MAX_SCOPES], exclusive[MAX_SCOPES];
                    bool valid = true;
                    loopi(set.used)
                    {
                        GLuint64EXT begin = 0, end = 0;
                        glGetQueryObjectui64v_(set.queries[2*i], GL_QUERY_RESULT, &begin);
                        glGetQueryObjectui64v_(set.queries[2*i + 1], GL_QUERY_RESULT, &end);
                        if(end < begin) valid = false;
                        elapsed[i] = exclusive[i] = end >= begin ? end - begin : 0;
                    }
                    if(!valid) { ++skipped; continue; }

                    for(int i = set.used - 1; i >= 0; --i)
                    {
                        const Scope &scope = set.scopes[i];
                        if(scope.parent >= 0) exclusive[scope.parent] -= min(exclusive[scope.parent], elapsed[i]);
                        else result.totalgpu += double(elapsed[i])*1e-6;
                        double ms = double(elapsed[i])*1e-6;
                        result.passes |= 1u << scope.pass;
                        result.inc[scope.pass] += ms;
                        result.exc[scope.pass] += double(exclusive[i])*1e-6;
                        if((scope.pass >= PROFILE_ALPHA && scope.pass <= PROFILE_MULTIPLY) ||
                           scope.pass == PROFILE_TRAIL_DRAW || scope.pass == PROFILE_DISTORT_DRAW) result.rendergpu += ms;
                        if(scope.material >= 0)
                        {
                            result.materialmask |= uint64_t(1) << scope.material;
                            result.material[scope.material] += ms;
                        }
                    }
                    result.gpuvalid = true;
                    if(result.generation == generation) pushhistory(gpuhistory, result);
                    if(Frame *out = captured(result.number)) copygpu(*out, result);
                }
            }

            bool hastimestamps()
            {
                if(checktimestamps)
                {
                    checktimestamps = false;
                    GLint bits = 0;
                    if(hasTQ && glQueryCounter_ && glGetQueryiv_ && glGenQueries_ && glDeleteQueries_ &&
                       glGetQueryObjectiv_ && glGetQueryObjectui64v_) glGetQueryiv_(GL_TIMESTAMP, GL_QUERY_COUNTER_BITS, &bits);
                    timestamps = bits > 0;
                }
                return timestamps;
            }

            void collectmemory()
            {
                const auto &buffers = poolallocations();
                const ShadowStats shadow = shadowstats();
                uint64_t curves = MAX_EMITTERS*CURVE_SAMPLES*(sizeof(CurveSample) + sizeof(TrailCurveSample));
                memory[MEM_POOL] = buffers[POOL];
                memory[MEM_LISTS] = buffers[ALIVE_A] + buffers[ALIVE_B] + buffers[DEAD] + buffers[SHADOW_CANDIDATES];
                memory[MEM_EMISSION] = buffers[REQUESTS];
                memory[MEM_CURVES] = buffers[EMITTERS] ? curves : 0;
                memory[MEM_DEFINITIONS] = buffers[MATERIALS] + buffers[EMITTERS] - memory[MEM_CURVES];
                memory[MEM_COLLISION] = worldbvh::collisionbytes();
                memory[MEM_SHADOW] = uint64_t(shadow.memory*1048576.0) + shadowmaskbytes();
                memory[MEM_OIT] = transparencybytes();
                memory[MEM_DISTORTION] = distortionbytes();
                memory[MEM_TRAILS] = buffers[TRAIL_HISTORY] + buffers[TRAIL_DRAW] + buffers[TRAIL_SORTED];
                memory[MEM_INDIRECT] = buffers[DRAW] + buffers[DISPATCH] + buffers[SORT_JOBS] + buffers[SHADOW_DRAW];
                memory[MEM_OTHER] = buffers[COUNTERS] + buffers[KEYS] + buffers[SORTED] +
                    (hassubmission() || environmentallocated ? sizeof(GPUEnvironment) : 0) + lightingbytes();
                memory[MEM_PROFILER] = buffers[STATS] + (censusbuffer ? sizeof(ProfileEffectCounts)*PROFILE_EFFECT_COUNT : 0);
                frame.bytes = 0;
                for(uint64_t bytes : memory) frame.bytes += bytes;
                frame.shadowprojections = shadow.activeprojections;
                frame.shadowres = shadow.resolution;
                frame.shadowslices = shadow.slices;
            }

            template<class Value>
            Summary summarize(const std::deque<Frame> &history, Value value)
            {
                double values[600], sum = 0;
                int count = 0;
                const int start = max(int(history.size()) - gpuparticlesprofilehistory, 0);
                for(int i = start; i < int(history.size()); ++i)
                {
                    double ms = value(history[i]);
                    if(ms < 0) continue;
                    values[count++] = ms;
                    sum += ms;
                }
                if(!count) return {};
                double latest = values[count - 1];
                std::sort(values, values + count);
                return { latest, sum/count, values[0], values[count - 1], values[(95*count + 99)/100 - 1], count };
            }

            void refreshhud()
            {
                if(totalmillis - lastrefresh < gpuparticlesprofileinterval) return;
                lastrefresh = totalmillis;
                gputotal = summarize(gpuhistory, [](const Frame &f) { return f.totalgpu; });
                cputotal = summarize(cpuhistory, [](const Frame &f) { return f.totalcpu; });
                displaygpu = gpuhistory.empty() ? emptyframe : gpuhistory.back();
                displaycpu = cpuhistory.empty() ? emptyframe : cpuhistory.back();
                displayframe = displaygpu.number;
                if(gpuparticlesprofile >= 2)
                {
                    loopi(PROFILE_GPU_COUNT)
                    {
                        passinc[i] = summarize(gpuhistory, [i](const Frame &f) { return f.passes & (1u << i) ? f.inc[i] : -1.0; });
                        passexc[i] = summarize(gpuhistory, [i](const Frame &f) { return f.passes & (1u << i) ? f.exc[i] : -1.0; });
                        passshare[i] = 0;
                        for(auto sample = gpuhistory.rbegin(); sample != gpuhistory.rend(); ++sample)
                        {
                            if(!(sample->passes & (1u << i))) continue;
                            if(sample->totalgpu > 0) passshare[i] = 100*sample->inc[i]/sample->totalgpu;
                            break;
                        }
                    }
                    loopi(PROFILE_CPU_COUNT) cpusummary[i] = summarize(cpuhistory, [i](const Frame &f) { return f.cpu[i]; });
                }
            }

            void clearhistory()
            {
                ++generation;
                gpuhistory.clear();
                cpuhistory.clear();
                lastrefresh = -2000;
                skipped = 0;
            }
        }

        void beginprofileframe(int number)
        {
            if(!initialized()) return;
            if(!frequency) frequency = SDL_GetPerformanceFrequency();
            const Uint64 start = SDL_GetPerformanceCounter();
            pollqueries();
            const int level = captureleft ? max(gpuparticlesprofile, 2) : gpuparticlesprofile;
            const int effectlevel = gpuparticlesprofileeffects;
            if(frame.number && (frame.level != level || frame.effects != effectlevel || frame.isolated != profileisolationactive))
                clearhistory();

            frame = {};
            frame.number = number;
            frame.generation = generation;
            frame.time = totalmillis;
            frame.level = level;
            frame.effects = effectlevel;
            frame.isolated = profileisolationactive;
            copystring(frame.isolationname, isolation.c_str());
            frame.mode = PARTICLE_DIRECT;
            memset(cputicks, 0, sizeof(cputicks));
            profilecollecting = true;
            censussampled = false;

            if(hastimestamps())
            {
                const int need = level >= 2 || effectlevel ? MAX_SCOPES : BASIC_SCOPES;
                loopi(QUERY_SETS)
                {
                    const int index = (nextset + i)%QUERY_SETS;
                    QuerySet &set = querysets[index];
                    if(set.pending) continue;
                    if(set.allocated < need)
                    {
                        glGenQueries_(2*(need - set.allocated), set.queries + 2*set.allocated);
                        set.allocated = need;
                    }
                    if(!set.queries[2*need - 1]) break;
                    nextset = (index + 1)%QUERY_SETS;
                    set.used = 0;
                    set.parent = set.last = -1;
                    set.overflow = false;
                    recording = &set;
                    break;
                }
                if(!recording) ++skipped;
            }
            cputicks[CPU_OVERHEAD] += SDL_GetPerformanceCounter() - start;
        }

        int detail::beginprofilegpu(ProfilePass pass, int material)
        {
            if(!recording || drawtex) return -1;
            QuerySet &set = *recording;
            if(frame.level < 2 && set.parent >= 0 && (material < 0 || !frame.effects)) return -1;
            if(set.used == set.allocated)
            {
                set.overflow = true;
                return -1;
            }
            if((pass == PROFILE_TRAIL_DRAW || pass == PROFILE_DISTORT_DRAW) && frame.effects == 0) return -1;
            if(pass == PROFILE_SIMULATE) environmentallocated = true;
            const Uint64 start = SDL_GetPerformanceCounter();
            int slot = set.used++;
            set.scopes[slot] = { pass, frame.effects ? material : -1, set.parent };
            set.parent = slot;
            glQueryCounter_(set.queries[2*slot], GL_TIMESTAMP);
            cputicks[CPU_OVERHEAD] += SDL_GetPerformanceCounter() - start;
            return slot;
        }

        void detail::endprofilegpu(int scope)
        {
            if(!recording) return;
            const Uint64 start = SDL_GetPerformanceCounter();
            QuerySet &set = *recording;
            glQueryCounter_(set.queries[2*scope + 1], GL_TIMESTAMP);
            set.last = scope;
            set.parent = set.scopes[scope].parent;
            cputicks[CPU_OVERHEAD] += SDL_GetPerformanceCounter() - start;
        }

        Uint64 detail::profileoverheadticks()
        {
            return cputicks[CPU_OVERHEAD];
        }

        void detail::recordprofilecpu(ProfileCPU pass, Uint64 ticks, Uint64 overhead)
        {
            if(!profilecollecting) return;
            if(pass != CPU_OVERHEAD) ticks -= min(ticks, cputicks[CPU_OVERHEAD] - overhead);
            cputicks[pass] += ticks;
        }

        void detail::profilecountdispatch(int count)
        {
            frame.dispatches += count;
        }

        void detail::profileviewport(int width, int height, int mode)
        {
            if(drawtex) return;
            frame.width = width;
            frame.height = height;
            frame.mode = mode;
        }

        void detail::ProfileDraws::draw(ProfilePass label, int material)
        {
            if(frame.effects) ++frame.batches[material];
            if(scope >= 0 && pass == label && frame.effects != 2)
            {
                Scope &group = recording->scopes[scope];
                if(group.material != material) group.material = -1;
                return;
            }
            close();
            pass = label;
            scope = beginprofilegpu(label, material);
        }

        void detail::ProfileDraws::submitted()
        {
            if(frame.effects == 2) close();
        }

        void detail::ProfileDraws::close()
        {
            if(scope < 0) return;
            endprofilegpu(scope);
            scope = -1;
        }

        void detail::updateprofilecensus(const GPUEnvironment &environment)
        {
            environmentallocated = true;
            if((!frame.effects && frame.level < 3) || totalmillis - lastcensusrequest < gpuparticlesprofileinterval) return;
            ProfileCPUTime cpu(CPU_OVERHEAD);
            if(!censusattempted)
            {
                censusattempted = true;
                censusprogram = compileprofilecensus();
                if(censusprogram) glGenBuffers_(1, &censusbuffer);
            }
            if(!censusbuffer) return;
            const ProfileEffectCounts zero[PROFILE_EFFECT_COUNT] = {};
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, censusbuffer);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero, GL_STREAM_COPY);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, EXTRA_BINDING, censusbuffer);
            bindbuffer(SOURCE_BINDING, Buffer(ALIVE_A + aliveside()));
            bindbuffer(DEST_BINDING, KEYS);
            glUseProgram_(censusprogram);
            glUniform1i_(glGetUniformLocation_(censusprogram, "profileSide"), aliveside());
            glUniform1ui_(glGetUniformLocation_(censusprogram, "profileCollisionModes"), environment.enabled ? environment.collisionmodes : 0);
            glUniform1i_(glGetUniformLocation_(censusprogram, "profileTrails"), trailsavailable());
            glDispatchComputeIndirect_(0);
            glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
            censussampled = true;
        }

        void endprofileframe(bool rendered)
        {
            if(!profilecollecting) return;
            const Uint64 start = SDL_GetPerformanceCounter();
            frame.fullwidth = vieww;
            frame.fullheight = viewh;
            frame.scale = gpuparticlesrenderscale;
            frame.oit = getvar("gpuparticlesoit");
            frame.lighting = gpuparticleslighting ? gpuparticleslightingquality : 0;
            frame.deformation = deformationquality();
            frame.distortion = distortionenabled() ? gpuparticlesdistortionquality : -1;
            frame.samples = msaalight ? msaasamples : 0;
            frame.shadowquality = gpuparticleshadows ? gpuparticleshadowquality : 0;
            frame.requestedshadowres = gpuparticleshadowres;
            frame.requestedshadowslices = gpuparticleshadowslices;
            frame.capacity = poolcapacity();
            frame.requested = requested;
            collectmemory();

            if(rendered && !mainmenu && (censussampled || captureleft || totalmillis - lastcounterrequest >= gpuparticlesprofileinterval) &&
               requestprofilestats(frame.number, censussampled ? censusbuffer : 0))
            {
                counterframe = frame;
                lastcounterrequest = totalmillis;
                memcpy(sampledrequests, requests, sizeof(requests));
                memset(sampledinstances, 0, sizeof(sampledinstances));
                if(frame.effects) profileinstances(sampledinstances);
                if(censussampled) lastcensusrequest = totalmillis;
            }

            cputicks[CPU_OVERHEAD] += SDL_GetPerformanceCounter() - start;
            cputicks[CPU_SIMULATION] -= min(cputicks[CPU_SIMULATION], cputicks[CPU_QUEUE] + cputicks[CPU_EMITTERS]);
            loopi(PROFILE_CPU_COUNT)
            {
                frame.cpu[i] = milliseconds(cputicks[i]);
                if(i != CPU_OVERHEAD) frame.totalcpu += frame.cpu[i];
            }

            if(recording)
            {
                if(recording->used)
                {
                    recording->frame = frame;
                    if(!rendered || mainmenu) recording->frame.generation = 0;
                    recording->pending = true;
                    if(recording->overflow) ++skipped;
                }
                else if(rendered && !mainmenu)
                {
                    frame.gpuvalid = true;
                    pushhistory(gpuhistory, frame);
                }
                recording = NULL;
            }
            if(rendered && !mainmenu) pushhistory(cpuhistory, frame);
            if(captureleft && rendered && !mainmenu && frame.number >= capturestart)
            {
                capture.push_back(frame);
                --captureleft;
            }
            profilecollecting = false;
        }

        void detail::profilequeue(const QueuedEmission &request)
        {
            requested += request.count;
            requests[request.material] += request.count;
            requests[MAX_MATERIALS + (request.flags & 63u)] += request.count;
        }

        void detail::profilecounters(int number, const PoolStats &stats, const ProfileEffectCounts *rows)
        {
            if(counterframe.number != number) return;
            Frame sample = counterframe;
            sample.stats = stats;
            sample.countervalid = true;
            if(Frame *out = captured(number)) copystats(*out, sample);
            if(number < counterfloor) return;
            if(countersvalid)
            {
                uint64_t submitted = sample.requested - previousrequested;
                uint32_t dropped = stats.dropped - counters.dropped;
                if(submitted >= dropped)
                {
                    spawned = submitted - dropped;
                    destroyed = max(int64_t(0), spawned + int64_t(stats.dead) - counters.dead);
                }
            }
            previousrequested = sample.requested;
            counters = stats;
            statstime = sample.time;
            countersvalid = true;

            if(rows || stats.dead == uint32_t(sample.capacity))
            {
                const int elapsed = sample.time - previoustime;
                loopi(PROFILE_EFFECT_COUNT)
                {
                    effects[i].counts = rows ? rows[i] : ProfileEffectCounts{};
                    effects[i].instances = i >= MAX_MATERIALS ? sampledinstances[i - MAX_MATERIALS] : 0;
                    effects[i].requestRate = previoustime && elapsed > 0 ? (sampledrequests[i] - previousrequests[i])*1000.0/elapsed : -1;
                }
                memcpy(previousrequests, sampledrequests, sizeof(previousrequests));
                previoustime = sample.time;
                effectsframe = number;
            }
        }

        void detail::profileinvalidatecounters()
        {
            counterfloor = frame.number + 1;
            countersvalid = false;
            spawned = destroyed = -1;
            effectsframe = previoustime = 0;
            lastcounterrequest = lastcensusrequest = -2000;
            memset(effects, 0, sizeof(effects));
            memset(requests, 0, sizeof(requests));
        }

        void detail::profiledefinitionschanged()
        {
            if(!gpuparticlesprofile) return;
            profileinvalidatecounters();
            clearhistory();
        }

        void detail::releaseprofiler()
        {
            loopi(QUERY_SETS)
            {
                QuerySet &set = querysets[i];
                if(set.allocated) glDeleteQueries_(2*set.allocated, set.queries);
                set = {};
            }
            if(censusprogram) glDeleteProgram_(censusprogram);
            if(censusbuffer) glDeleteBuffers_(1, &censusbuffer);
            censusprogram = censusbuffer = 0;
            censusattempted = environmentallocated = timestamps = false;
            checktimestamps = true;
            profilecollecting = false;
            recording = NULL;
            profileinvalidatecounters();
            frame = {};
            clearhistory();
        }

        void detail::refreshprofileisolation()
        {
            memset(isolationmask, 0, sizeof(isolationmask));
            if(!profileisolationactive) return;
            const Definitions &defs = currentdefinitions();
            const int material = finddefinition(defs.materials, isolation.c_str()), emitter = finddefinition(defs.emitters, isolation.c_str());
            if(material >= 0) isolationmask[material/32] |= 1u << (material%32);
            if(emitter >= 0) isolationmask[2 + emitter/32] |= 1u << (emitter%32);
        }

        bool detail::profilevisiblematerial(int material)
        {
            return isolationmask[2] || isolationmask[3] || (material >= 0 && (isolationmask[material/32] & (1u << (material%32))));
        }

        void detail::uploadprofileisolation(GLuint program, GLint uniform)
        {
            if(program && uniform >= 0) glUniform4ui_(uniform, isolationmask[0], isolationmask[1], isolationmask[2], isolationmask[3]);
        }

        void detail::profilefilter(const char *name)
        {
            filter = name;
            effectoffset = 0;
            lastrefresh = -2000;
        }

        void detail::profileisolate(const char *name)
        {
            if(*name)
            {
                const Definitions &defs = currentdefinitions();
                if(finddefinition(defs.materials, name) < 0 && finddefinition(defs.emitters, name) < 0)
                {
                    conoutf(CON_WARN, "[GPU Particles] Unknown material or emitter '%s'", name);
                    return;
                }
            }
            isolation = name;
            profileisolationactive = !isolation.empty();
            refreshprofileisolation();
            if(initialized() && !profileisolationactive)
            {
                const ShaderPrograms &programs = shaderprograms();
                GLint previous = 0;
                glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
                glUseProgram_(programs.drawprogram);
                uploadprofileisolation(programs.drawprogram, programs.drawisolation);
                if(programs.distortiondraw)
                {
                    glUseProgram_(programs.distortiondraw);
                    uploadprofileisolation(programs.distortiondraw, programs.distortionisolation);
                }
                glUseProgram_(GLuint(previous));
            }
            clearhistory();
        }

        void detail::profilecapture(int count)
        {
            if(count <= 0)
            {
                captureleft = 0;
                conoutf(CON_INIT, "[GPU Particles] Capture stopped at %d frames", int(capture.size()));
                return;
            }
            if(!initialized())
            {
                conoutf(CON_WARN, "[GPU Particles] The GPU particle backend must be active to capture a profile");
                return;
            }
            capture.clear();
            captureleft = min(count, int(MAX_CAPTURE));
            capture.reserve(captureleft);
            capturestart = frame.number + 1;
            if(!gpuparticlesprofile) setvar("gpuparticlesprofile", 2);
            conoutf(CON_INIT, "[GPU Particles] Capturing %d rendered frames", captureleft);
        }

        void detail::profileexport(const char *filename)
        {
            if(!*filename || capture.empty())
            {
                conoutf(CON_WARN, "[GPU Particles] Supply a CSV filename after recording a capture");
                return;
            }
            if(initialized()) pollqueries();
            stream *out = openfile(filename, "w");
            if(!out)
            {
                conoutf(CON_ERROR, "[GPU Particles] Could not open '%s'", filename);
                return;
            }
            out->printf("frame,active_particles,pool_capacity,requested_scale,particle_width,particle_height,scene_width,scene_height,"
                        "transparency_mode,"
                        "oit_enabled,lighting_quality,shadow_resolution,shadow_slices,shadow_projections,deformation_quality,distortion_quality,"
                        "msaa_samples,isolation_name,effect_level,compute_dispatches,allocated_bytes,cpu_ms,profiler_cpu_ms,gpu_total_ms");
            loopi(PROFILE_GPU_COUNT) out->printf(",%s_inclusive_ms,%s_exclusive_ms", gpucolumns[i], gpucolumns[i]);
            out->printf(",cpu_legacy_ms,cpu_emitters_ms,cpu_queue_ms,cpu_definitions_ms,cpu_simulation_ms,cpu_render_ms,"
                        "shadow_quality,requested_shadow_resolution,requested_shadow_slices\n");
            for(const Frame &entry : capture)
            {
                out->printf("%d,", entry.number);
                if(entry.countervalid) out->printf("%u", uint32_t(entry.capacity) - entry.stats.dead);
                out->printf(",%d,%.4f,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%d,%d,%.0f,%.6f,%.6f,",
                            entry.capacity, entry.scale, entry.width, entry.height, entry.fullwidth, entry.fullheight, entry.mode, entry.oit,
                            entry.lighting, entry.shadowres, entry.shadowslices, entry.shadowprojections, entry.deformation, entry.distortion,
                            entry.samples, entry.isolationname, entry.effects, entry.dispatches, double(entry.bytes),
                            entry.totalcpu, entry.cpu[CPU_OVERHEAD]);
                if(entry.gpuvalid) out->printf("%.6f", entry.totalgpu);
                loopi(PROFILE_GPU_COUNT)
                {
                    if(entry.passes & (1u << i)) out->printf(",%.6f,%.6f", entry.inc[i], entry.exc[i]);
                    else out->printf(",,");
                }
                loopi(CPU_OVERHEAD) out->printf(",%.6f", entry.cpu[i]);
                out->printf(",%d,%d,%d\n", entry.shadowquality, entry.requestedshadowres, entry.requestedshadowslices);
            }
            delete out;
            conoutf(CON_INIT, "[GPU Particles] Exported %d frames to '%s'", int(capture.size()), filename);
        }

        void detail::profilesuspend()
        {
            captureleft = 0;
            clearhistory();
            profileinvalidatecounters();
        }

        void detail::profilereset()
        {
            clearhistory();
            profileinvalidatecounters();
            capture.clear();
            captureleft = capturestart = 0;
        }

        namespace
        {
            struct Overlay
            {
                float x, y, step, bottom;

                void line(const char *format, ...)
                {
                    if(y + step > bottom) return;
                    defvformatstring(message, format, format);
                    draw_text(message, x, y);
                    y += step;
                }

                void timing(const char *name, const Summary &inclusive, const Summary &exclusive, double share)
                {
                    if(!inclusive.count) return;
                    line("%s%s  %.3f / %.3f  %.3f  %.3f  %.3f  %.3f  %.0f%%", inclusive.latest > gpuparticlesprofilebudget ? "\f3" : "\f7",
                         name, inclusive.latest, exclusive.latest, inclusive.mean, inclusive.low, inclusive.high, inclusive.p95,
                         share);
                }
            };

            void drawhistory(Overlay &hud)
            {
                if(!gpuparticlesprofilegraph || gpuhistory.size() < 2 || hud.y + 3*hud.step > hud.bottom) return;
                hud.line("GPU history  %.3f avg  %.3f p95  %.3f peak", gputotal.mean, gputotal.p95, gputotal.high);
                const float width = 17*FONTH, height = 2*hud.step;
                const double scale = max(double(gpuparticlesprofilebudget), gputotal.high);
                const int first = max(int(gpuhistory.size()) - gpuparticlesprofilehistory, 0), last = int(gpuhistory.size()) - 1;
                const int span = gpuhistory.back().number - gpuhistory[first].number;
                if(span <= 0) return;
                hudnotextureshader->set();
                gle::colorf(0.35f, 0.9f, 0.8f, 1);
                gle::defvertex(2);
                gle::begin(GL_LINES);
                for(int i = first + 1; i <= last; ++i)
                {
                    const Frame &a = gpuhistory[i - 1], &b = gpuhistory[i];
                    if(b.number != a.number + 1) continue;
                    gle::attribf(hud.x + width*(a.number - gpuhistory[first].number)/span, hud.y + height*(1 - a.totalgpu/scale));
                    gle::attribf(hud.x + width*(b.number - gpuhistory[first].number)/span, hud.y + height*(1 - b.totalgpu/scale));
                }
                gle::end();
                resethudshader();
                hud.y += height;
            }

            void draweffects(Overlay &hud)
            {
                if(!gpuparticlesprofileeffects)
                {
                    hud.line("Set gpuparticlesprofileeffects to 1 or 2");
                    return;
                }
                const Definitions &defs = currentdefinitions();
                const bool emitters = page == 2;
                const int first = emitters ? MAX_MATERIALS : 0, end = emitters ? PROFILE_EFFECT_COUNT : MAX_MATERIALS;
                const auto name = [&](int id) { return emitters ? defs.emitters[id - MAX_MATERIALS].name : defs.materials[id].name; };
                int ranked[PROFILE_EFFECT_COUNT], count = 0;
                for(int i = first; i < end; ++i)
                    if(name(i)[0] && (filter.empty() || strstr(name(i), filter.c_str()))) ranked[count++] = i;
                std::sort(ranked, ranked + count, [emitters](int a, int b)
                {
                    if(!emitters && displaygpu.material[a] != displaygpu.material[b]) return displaygpu.material[a] > displaygpu.material[b];
                    return effects[a].counts.live > effects[b].counts.live;
                });
                hud.line(emitters ? "\f2Emitters  |  GPU draw timings are shared" :
                         "\f2Materials  |  Direct timestamps and share of timed draw work");
                if(effectsframe) hud.line("Census frame %d  |  Timing frame %d", effectsframe, displayframe);
                else hud.line("Effect counts unavailable");
                hud.line("Name  |  Live / visible / shadow / collision / trail  |  Requests/sec  |  %s  |  GPU", emitters ? "Instances" : "Draws");
                const int start = min(effectoffset, max(count - 1, 0));
                const int limit = min(count, start + gpuparticlesprofilemaxeffects);
                for(int i = start; i < limit; ++i)
                {
                    int id = ranked[i];
                    const EffectRow &row = effects[id];
                    const ProfileEffectCounts &stats = row.counts;
                    char live[96], measured[64], rate[32];
                    if(effectsframe)
                        formatstring(live, "%u / %u / %u / %u / %u", stats.live, stats.visible, stats.shadowenabled, stats.collisionenabled,
                                     stats.trailenabled);
                    else copystring(live, "n/a");
                    if(!emitters && (displaygpu.materialmask & (uint64_t(1) << id)))
                        formatstring(measured, "%.3f ms (%.1f%%)", displaygpu.material[id],
                                     displaygpu.rendergpu > 0 ? 100*displaygpu.material[id]/displaygpu.rendergpu : 0);
                    else
                    {
                        const bool shared = displaygpu.rendergpu > 0 && (emitters ? stats.visible || stats.trailenabled : displaycpu.batches[id] > 0);
                        copystring(measured, shared ? "shared" : "n/a");
                    }
                    if(effectsframe && row.requestRate >= 0) formatstring(rate, "%.0f", row.requestRate);
                    else copystring(rate, "-");
                    hud.line("%s  |  %s  |  %s  |  %d  |  %s", name(id), live, rate,
                             emitters ? row.instances : displaycpu.batches[id], measured);
                }
                hud.line("%d matches  |  gpuparticlesprofileview %d <offset>", count, page);
            }

            void drawresources(Overlay &hud)
            {
                hud.line("\f2Resource allocations");
                if(gpuparticlesprofilememory)
                {
                    hud.line("%.2f MiB tracked GPU allocations", displaycpu.bytes/1048576.0);
                    loopi(NUM_MEMORY) if(memory[i]) hud.line("%s  %.2f MiB", memorylabels[i], memory[i]/1048576.0);
                    int queries = 0;
                    for(const QuerySet &set : querysets) queries += 2*set.allocated;
                    hud.line("%d query objects  |  CPU history/capture %.2f MiB", queries,
                             (sizeof(Frame)*(gpuhistory.size() + cpuhistory.size() + capture.capacity()) + sizeof(querysets))/1048576.0);
                    hud.line("Optical shadows %d px  |  %d slices/projection  |  %d trail slots",
                             displaycpu.shadowres, displaycpu.shadowslices, trailcapacity());
                }
                hud.line("Pool %d slots  |  %d emitter instances", displaycpu.capacity, instancecount());
                hud.line("Dispatches submitted %d  |  Shadow projections %d", displaycpu.dispatches, displaycpu.shadowprojections);
                const Definitions &defs = currentdefinitions();
                int materials = 0, emitters = 0;
                for(const auto &material : defs.materials) materials += material.name[0] != 0;
                for(const auto &emitter : defs.emitters) emitters += emitter.name[0] != 0;
                const EmissionStats queue = emissionstats();
                hud.line("%d materials  |  %d emitter definitions  |  %d requests queued", materials, emitters, queue.queued);
                hud.line("CPU emission drops %.0f  |  Legacy queue overflows %.0f", double(queue.dropped), double(queue.legacyoverflow));
                if(!countersvalid) return;
                hud.line("Async counters  |  %d ms old", totalmillis - statstime);
                hud.line("Draw commands %u  |  Dropped particles %u (cumulative)", counters.draws, counters.dropped);
                hud.line("Collision queries %u  |  Hits %u  |  Sleeping %u", counters.queries, counters.intersections, counters.sleeping);
                hud.line("Distortion particles %u  |  Draw commands %u", counters.distortionparticles, counters.distortiondraws);
                hud.line("Active trails %u  |  Trail draw references %u  |  Segments generated %u (cumulative)",
                         counters.trails, counters.traildraws, counters.generatedtrailsegments);
                if(spawned >= 0) hud.line("Since previous sample  |  Spawned %.0f  |  Destroyed %.0f", double(spawned), double(destroyed));
                if(effectsframe)
                {
                    ProfileEffectCounts totals = {};
                    loopi(MAX_MATERIALS)
                    {
                        totals.visible += effects[i].counts.visible;
                        totals.culled += effects[i].counts.culled;
                        totals.shadowenabled += effects[i].counts.shadowenabled;
                    }
                    hud.line("Billboard candidates %u  |  Frustum-culled %u  |  Shadow-enabled %u",
                             totals.visible, totals.culled, totals.shadowenabled);
                }
            }
        }

        void detail::profileview(int view, int offset)
        {
            page = clamp(view, 0, 4);
            effectoffset = max(offset, 0);
        }

        void drawprofile(int width, int height, float scale)
        {
            ProfileCPUTime cpu(CPU_OVERHEAD);
            refreshhud();
            const float units = scale*gpuparticlesprofilescale;
            const float w = width/units, h = height/units, step = FONTH*1.05f;
            const float x = max(w - 43*FONTH, 0.0f)*gpuparticlesprofilex/100.0f;
            const float y = max(h - 11*FONTH, 0.0f)*gpuparticlesprofiley/100.0f;
            Overlay hud = { x, y, step, h };
            pushhudscale(units);
            resethudshader();
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            hud.line("\f2GPU PARTICLE PROFILER");
            if(!initialized()) hud.line("GPU particle backend inactive");
            else
            {
                if(profileisolationactive) hud.line("\f3Isolation diagnostic  |  %s  |  Camera and distortion draws", isolation.c_str());
                else if(gpuparticlesprofileeffects == 2) hud.line("\f3Detailed draw diagnostic  |  Material batches");
                if(gputotal.count)
                    hud.line("%sGPU %.3f ms  \f7CPU %.3f ms  |  %.1f%% of 60 FPS  |  %.0f%% of %.1f ms budget",
                             gputotal.latest > gpuparticlesprofilebudget ? "\f3" : "\f7", gputotal.latest, cputotal.latest,
                             gputotal.latest*6, gputotal.latest*100/gpuparticlesprofilebudget, gpuparticlesprofilebudget);
                else hud.line(timestamps ? "GPU timings pending  |  CPU %.3f ms" : "GPU timestamps unavailable  |  CPU %.3f ms", cputotal.latest);
                if(countersvalid) hud.line("Active particles %u / %d", uint32_t(poolcapacity()) - counters.dead, poolcapacity());
                if(displaycpu.width && displaycpu.fullwidth && displaycpu.fullheight)
                    hud.line("%d x %d particle buffer  |  %.1f%% of scene pixels  |  Configured scale %.2f",
                             displaycpu.width, displaycpu.height,
                             100.0*displaycpu.width*displaycpu.height/(double(displaycpu.fullwidth)*displaycpu.fullheight), displaycpu.scale);
                hud.line("CPU avg %.3f  min %.3f  max %.3f  p95 %.3f ms  |  %d GPU frames skipped",
                         cputotal.mean, cputotal.low, cputotal.high, cputotal.p95, skipped);
                if(gputotal.count) hud.line("GPU avg %.3f  min %.3f  max %.3f  p95 %.3f ms",
                                             gputotal.mean, gputotal.low, gputotal.high, gputotal.p95);
                if(captureleft || !capture.empty()) hud.line("Capture  |  %d recorded  |  %d remaining", int(capture.size()), captureleft);
                if(page == 1 || page == 2) draweffects(hud);
                else if(page == 3 && gpuparticlesprofile >= 3) drawresources(hud);
                else if(page == 4 && gpuparticlesprofile >= 2)
                {
                    hud.line("\f2CPU submission  |  Latest  |  Avg  |  Min  |  Max  |  P95");
                    loopi(PROFILE_CPU_COUNT)
                    {
                        const Summary &s = cpusummary[i];
                        hud.line("%s  %.3f  %.3f  %.3f  %.3f  %.3f", cpulabels[i], s.latest, s.mean, s.low, s.high, s.p95);
                    }
                }
                else
                {
                    drawhistory(hud);
                    if(gpuparticlesprofile >= 2)
                    {
                        hud.line("\f2GPU pass  |  Latest incl / excl  |  Avg  |  Min  |  Max  |  P95  |  Share");
                        int offset = effectoffset;
                        loopi(PROFILE_GPU_COUNT) if(passinc[i].count && --offset < 0)
                            hud.timing(gpulabels[i], passinc[i], passexc[i], passshare[i]);
                    }
                }
            }
            pophudmatrix();
        }
    }
}
