#include "../../engine/engine.h"
#include "particles.h"
#include <cinttypes>

extern int usetimers;

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static PFNGLFENCESYNCPROC fenceSync = NULL;
        static PFNGLCLIENTWAITSYNCPROC clientWaitSync = NULL;
        static PFNGLDELETESYNCPROC deleteSync = NULL;
        static GLsync statsfence = NULL;
        static PoolStats stats = {};
        static int profilestatsframe = 0;
        static bool profileeffectspending = false;
        static bool collisionstatsrequested = false, collisionstatspending = false, collisiontimed = false;

        static bool distortionstatspending = false, trailstatspending = false;
        static GLuint collisionqueries[2] = {};

        struct ParticleTiming
        {
            GLuint queries[2] = {};
            bool pending = false;
            double milliseconds = -1;

            void poll()
            {
                if(!pending) return;
                GLint available = 0;
                glGetQueryObjectiv_(queries[1], GL_QUERY_RESULT_AVAILABLE, &available);
                if(!available) return;
                GLuint64EXT first = 0, last = 0;
                glGetQueryObjectui64v_(queries[0], GL_QUERY_RESULT, &first);
                glGetQueryObjectui64v_(queries[1], GL_QUERY_RESULT, &last);
                milliseconds = double(last >= first ? last - first : 0)*1e-6;
                pending = false;
            }

            bool begin()
            {
                poll();
                if(!hasTQ || pending || !glQueryCounter_ || !glGenQueries_ || !glDeleteQueries_ ||
                   !glGetQueryObjectiv_ || !glGetQueryObjectui64v_) return false;
                if(!queries[0]) glGenQueries_(2, queries);
                if(!queries[0] || !queries[1]) return false;
                glQueryCounter_(queries[0], GL_TIMESTAMP);
                return true;
            }

            void end(bool enabled)
            {
                if(!enabled) return;
                glQueryCounter_(queries[1], GL_TIMESTAMP);
                pending = true;
            }

            void cleanup()
            {
                if(queries[0]) glDeleteQueries_(2, queries);
                queries[0] = queries[1] = 0;
                pending = false;
                milliseconds = -1;
            }
        };

        static ParticleTiming timings[NUM_TIMINGS];
        static bool timingrequested[NUM_TIMINGS];

        bool detail::begintiming(TimingPass pass)
        {
            bool timed = (usetimers || timingrequested[pass]) && timings[pass].begin();
            if(timed) timingrequested[pass] = false;
            return timed;
        }

        void detail::endtiming(TimingPass pass, bool timed)
        {
            timings[pass].end(timed);
        }

        void detail::initstats()
        {
            fenceSync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
            clientWaitSync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
            deleteSync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
        }

        void detail::releasestatsfence()
        {
            profilestatsframe = 0;
            profileeffectspending = false;
            if(statsfence)
            {
                deleteSync(statsfence);
                statsfence = NULL;
            }
        }

        void detail::releasequeries()
        {
            for(ParticleTiming &timing : timings) timing.cleanup();
            for(bool &request : timingrequested) request = false;
            if(collisionqueries[0]) glDeleteQueries_(2, collisionqueries);
            collisionqueries[0] = collisionqueries[1] = 0;
            collisionstatsrequested = collisionstatspending = collisiontimed = false;
            trailstatspending = false;
        }

        void detail::report()
        {
            const Limits limits = querylimits();
            conoutf(CON_INIT, "[GPU Particles] Requested: %s, active: %s",
                    gpuparticles ? "GPU" : "legacy", initialized() ? "GPU with compatibility fallbacks" : "legacy");
            conoutf(CON_INIT, "[GPU Particles] Compatible: %s, compute: %s, SSBO/32-bit atomics: %s, memory barrier: %s",
                    limits.capacity >= MIN_CAPACITY ? "yes" : "no", glcomputeversion ? "yes" : "no", hasSSBO ? "yes" : "no",
                    glMemoryBarrier_ ? "yes" : "no");
            conoutf(CON_INIT, "[GPU Particles] SSBO bindings: %d, compute blocks: %d, vertex blocks: %d, max block: %" PRId64
                    " bytes, max X groups: %d",
                    limits.bindings, limits.computeblocks, limits.vertexblocks, static_cast<int64_t>(limits.blocksize), limits.groups);
            if(initialized()) conoutf(CON_INIT, "[GPU Particles] Capacity %d (requested %d), stride %d bytes, workgroup %d",
                                      poolcapacity(), gpuparticlesmax, int(sizeof(GPUParticle)), poolworkgroupsize());
        }

        template<class Definition, size_t N>
        static int definitioncount(const Definition (&entries)[N])
        {
            int count = 0;
            for(const Definition &entry : entries) count += entry.name[0] != '\0';
            return count;
        }

        static void printstats()
        {
            const Definitions &definitions = currentdefinitions();
            const int capacity = poolcapacity();
            conoutf(CON_INIT, "[GPU Particles] Capacity %d, materials %d, emitters %d, instances %d",
                    capacity, definitioncount(definitions.materials), definitioncount(definitions.emitters), instancecount());
            if(!initialized()) return;
            size_t sortbytes = ((capacity + SORT_TILE - 1)/SORT_TILE + END_BATCHES*DEPTH_BINS)*4*sizeof(uint32_t) +
                (SORT_FINAL_STAGE + 1)*sizeof(DispatchCommand);
            size_t bytes = size_t(capacity) * (sizeof(GPUParticle) + 7*sizeof(uint32_t)) + sortbytes + sizeof(PoolCounters) +
                MAX_REQUESTS*sizeof(QueuedEmission) + sizeof(DispatchCommand) + END_BATCHES*sizeof(DrawCommand) +
                MAX_MATERIALS*sizeof(GPUMaterial) + MAX_EMITTERS*sizeof(GPUEmitter) + sizeof(stats) + sizeof(GPUEnvironment) +
                trailbuffersize(TRAIL_HISTORY) + trailbuffersize(TRAIL_DRAW) + trailbuffersize(TRAIL_SORTED);
            const EmissionStats emissions = emissionstats();
            conoutf(CON_INIT, "[GPU Particles] Buffer memory %.2f MiB, requests queued %d, submitted %" PRIu64 ", CPU drops %" PRIu64
                    ", legacy queue overflows %" PRIu64,
                    bytes/(1024.0*1024.0), emissions.queued, static_cast<uint64_t>(emissions.submitted),
                    static_cast<uint64_t>(emissions.dropped), static_cast<uint64_t>(emissions.legacyoverflow));
            reporttransparency();
            reportdistortion();
        }

        static bool statsavailable()
        {
            return fenceSync && clientWaitSync && deleteSync && glCopyBufferSubData_ && glGetBufferSubData_;
        }

        static void snapshotstats(bool collision, bool distortion = false, bool trail = false, int profileframe = 0, GLuint census = 0)
        {
            const auto &buffers = buffernames();
            GLint readbinding = 0, writebinding = 0;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &readbinding);
            glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &writebinding);
            glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
            glBindBuffer_(GL_COPY_READ_BUFFER, buffers[COUNTERS]);
            glBindBuffer_(GL_COPY_WRITE_BUFFER, buffers[STATS]);
            glCopyBufferSubData_(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(stats));
            if(census)
            {
                glBindBuffer_(GL_COPY_READ_BUFFER, census);
                glCopyBufferSubData_(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, sizeof(stats), PROFILE_EFFECT_COUNT*sizeof(ProfileEffectCounts));
            }
            glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(readbinding));
            glBindBuffer_(GL_COPY_WRITE_BUFFER, GLuint(writebinding));
            profilestatsframe = profileframe;
            profileeffectspending = census != 0;
            collisionstatspending = collision;
            distortionstatspending = distortion;
            trailstatspending = trail;
            statsfence = fenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if(statsfence && !profileframe) glFlush();
        }

        bool detail::requestprofilestats(int frame, GLuint census)
        {
            if(!initialized() || !statsavailable() || statsfence) return false;
            snapshotstats(false, false, false, frame, census);
            return statsfence != NULL;
        }

        void pollstats()
        {
            if(!statsfence) return;
            ProfileCPUTime profile(CPU_OVERHEAD, profilestatsframe != 0);
            GLenum status = clientWaitSync(statsfence, 0, 0);
            if(status == GL_TIMEOUT_EXPIRED) return;
            if(status != GL_WAIT_FAILED && collisionstatspending && collisiontimed)
            {
                GLint available = 0;
                glGetQueryObjectiv_(collisionqueries[1], GL_QUERY_RESULT_AVAILABLE, &available);
                if(!available) return;
            }
            deleteSync(statsfence);
            statsfence = NULL;
            if(status == GL_WAIT_FAILED)
            {
                conoutf(CON_WARN, "[GPU Particles] GPU stats fence failed");
                return;
            }
            const auto &buffers = buffernames();
            GLint binding = 0;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &binding);
            glBindBuffer_(GL_COPY_READ_BUFFER, buffers[STATS]);
            glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, sizeof(stats), &stats);
            if(profilestatsframe)
            {
                ProfileEffectCounts effects[PROFILE_EFFECT_COUNT];
                if(profileeffectspending) glGetBufferSubData_(GL_COPY_READ_BUFFER, sizeof(stats), sizeof(effects), effects);
                profilecounters(profilestatsframe, stats, profileeffectspending ? effects : NULL);
                profilestatsframe = 0;
                profileeffectspending = false;
                glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(binding));
                return;
            }
            glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(binding));
            if(collisionstatspending)
            {
                conoutf(CON_INIT, "[GPU Particles] Collision frame: %u queries, %u intersections, %u sleeping, %u events, %u event drops",
                        stats.queries, stats.intersections, stats.sleeping, min(stats.events, uint32_t(MAX_COLLISION_EVENTS)), stats.droppedevents);
                if(collisiontimed)
                {
                    GLuint64EXT begin = 0, end = 0;
                    glGetQueryObjectui64v_(collisionqueries[0], GL_QUERY_RESULT, &begin);
                    glGetQueryObjectui64v_(collisionqueries[1], GL_QUERY_RESULT, &end);
                    conoutf(CON_INIT, "[GPU Particles] Simulation GPU time %.3f ms", double(end >= begin ? end - begin : 0) * 1e-6);
                }
                else conoutf(CON_INIT, "[GPU Particles] Simulation GPU time unavailable");
            }
            else if(distortionstatspending)
                conoutf(CON_INIT, "[GPU Particles] GPU snapshot: %u distortion batches, %u submitted distortion particles",
                        stats.distortiondraws, stats.distortionparticles);
            else if(!trailstatspending)
                conoutf(CON_INIT, "[GPU Particles] GPU snapshot: %u live, %u draw batches, %u pool drops",
                        uint32_t(poolcapacity()) - stats.dead, stats.draws, stats.dropped);
            if(trailstatspending)
            {
                conoutf(CON_INIT, "[GPU Particles] %u trails, %u tracer heads, %u live samples, %u generated segments, %u trail allocation drops",
                        stats.trails, stats.tracers, stats.trailsamples, stats.traildraws, stats.traildrops);
                conoutf(CON_INIT, "[GPU Particles] Since reset: %u trail allocations, %u tracer sprites, %u generated segments",
                        stats.createdtrails, stats.createdtracers, stats.generatedtrailsegments);
            }
        }

        void detail::requeststats()
        {
            printstats();
            if(initialized() && !statsavailable()) conoutf(CON_WARN, "[GPU Particles] Asynchronous GPU statistics unavailable");
            else if(initialized() && !statsfence) snapshotstats(false);
        }

        void detail::requesttrailstats()
        {
            if(!initialized() || !trailsavailable())
            {
                conoutf(CON_INIT, "[GPU Particles] Trail pool inactive (GPU backend %s, trails %s)",
                        initialized() ? "active" : "inactive", gpuparticletrails ? "requested" : "disabled");
                return;
            }
            const GLsizeiptr bytes = trailbuffersize(TRAIL_HISTORY) + trailbuffersize(TRAIL_DRAW) + trailbuffersize(TRAIL_SORTED);
            conoutf(CON_INIT, "[GPU Particles] Trail pool %d slots, up to %d segments each, %.2f MiB",
                    trailcapacity(), gpuparticletrailsegments, bytes/(1024.0*1024.0));
            ParticleTiming &timing = timings[TRAIL_TIMING];
            timing.poll();
            if(timing.milliseconds >= 0) conoutf(CON_INIT, "[GPU Particles] Trail drawing GPU time %.3f ms", timing.milliseconds);
            else conoutf(CON_INIT, "[GPU Particles] Trail drawing GPU time pending or unavailable");
            timingrequested[TRAIL_TIMING] = true;
            if(!statsavailable()) conoutf(CON_WARN, "[GPU Particles] Asynchronous GPU statistics unavailable");
            else if(!statsfence) snapshotstats(false, false, true);
            else trailstatspending = true;
        }

        void detail::requestcollisionstats()
        {
            conoutf(CON_INIT, "[GPU Particles] Shared collision BVH %s, generation %u, node and triangle buffers %.2f MiB, events %d",
                    worldcollisionsavailable() && worldbvh::ready() ? "ready" : "unavailable", worldbvh::generation(),
                    worldbvh::collisionbytes() / (1024.0 * 1024.0), MAX_COLLISION_EVENTS);
            if(!initialized() || !statsavailable()) conoutf(CON_WARN, "[GPU Particles] Asynchronous GPU statistics unavailable");
            else collisionstatsrequested = true;
        }

        void detail::idlecollisionstats()
        {
            if(collisionstatsrequested && !statsfence)
            {
                conoutf(CON_INIT, "[GPU Particles] Collision frame idle. No simulation dispatched.");
                collisionstatsrequested = false;
            }
        }

        void detail::collectcollisionstats()
        {
            if(collisionstatsrequested && !statsfence)
            {
                snapshotstats(true);
                collisionstatsrequested = false;
            }
        }

        bool detail::begincollisiontiming()
        {
            bool sample = collisionstatsrequested && !statsfence;
            bool timed = sample && hasTQ && glQueryCounter_ && glGetQueryObjectui64v_ && glGetQueryObjectiv_ && glGenQueries_ && glDeleteQueries_;
            if(sample) collisiontimed = timed;
            if(timed)
            {
                if(!collisionqueries[0]) glGenQueries_(2, collisionqueries);
                glQueryCounter_(collisionqueries[0], GL_TIMESTAMP);
            }
            return timed;
        }

        void detail::endcollisiontiming(bool timed)
        {
            if(timed) glQueryCounter_(collisionqueries[1], GL_TIMESTAMP);
        }

        void detail::requestshadowstats()
        {
            const ShadowStats shadow = shadowstats();
            conoutf(CON_INIT, "[GPU Particles] Optical shadow projections %d/%d, resolution %d, slices %d, texture %.2f MiB",
                    shadow.activeprojections, shadow.maxprojections, shadow.resolution, shadow.slices, shadow.memory);
            timings[SHADOW_TIMING].poll();
            timings[LIGHTING_TIMING].poll();
            timings[FILTER_TIMING].poll();
            if(timings[SHADOW_TIMING].milliseconds >= 0)
                conoutf(CON_INIT, "[GPU Particles] Optical shadow GPU time %.3f ms", timings[SHADOW_TIMING].milliseconds);
            if(timings[LIGHTING_TIMING].milliseconds >= 0)
                conoutf(CON_INIT, "[GPU Particles] Forward lighting GPU time %.3f ms", timings[LIGHTING_TIMING].milliseconds);
            if(timings[FILTER_TIMING].milliseconds >= 0)
                conoutf(CON_INIT, "[GPU Particles] Optical filtering GPU time %.3f ms", timings[FILTER_TIMING].milliseconds);
            timingrequested[SHADOW_TIMING] = timingrequested[LIGHTING_TIMING] = timingrequested[FILTER_TIMING] = true;
        }

        void detail::requestoitstats()
        {
            reporttransparency();
            if(!initialized() || !hasTQ)
            {
                conoutf(CON_INIT, "[GPU Particles] Transparency GPU timestamps unavailable");
                return;
            }
            const char *names[] =
            {
                "Scene depth preparation", "Transparent rendering", "Weighted accumulation",
                "Resolve and upsampling", "HDR composition (includes resolve)", "Total transparency pass"
            };
            loopi(sizeof(names)/sizeof(names[0]))
            {
                const int pass = DEPTH_REDUCTION_TIMING + i;
                timings[pass].poll();
                if(timings[pass].milliseconds >= 0)
                    conoutf(CON_INIT, "[GPU Particles] %s GPU time %.3f ms", names[i], timings[pass].milliseconds);
                timingrequested[pass] = true;
            }
        }

        void detail::requestdistortionstats()
        {
            reportdistortion();
            if(!initialized()) return;
            if(hassubmission() && statsavailable() && !statsfence) snapshotstats(false, true);
            if(!hasTQ) return;
            const char *names[] = { "Distortion accumulation", "Distortion reconstruction", "HDR refraction resolve" };
            loopi(sizeof(names)/sizeof(names[0]))
            {
                int pass = DISTORTION_ACCUM_TIMING + i;
                timings[pass].poll();
                if(timings[pass].milliseconds >= 0)
                    conoutf(CON_INIT, "[GPU Particles] %s GPU time %.3f ms", names[i], timings[pass].milliseconds);
                timingrequested[pass] = true;
            }
        }

        void drawshadowdebug()
        {
            if(!hasshadowmap() || !gpuparticleshadowdebug || !ensureshadowdebugprogram()) return;
            const ShaderPrograms &programs = shaderprograms();
            ProgramBindings previous(0);
            GLint oldvao = 0, active = 0;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &oldvao);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            ParticleTextureBinding optical = { GL_TEXTURE15, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 };
            optical.save();
            glBindTexture(GL_TEXTURE_3D, shadowdebugtexture());
            const GLenum disabled[] = { GL_DEPTH_TEST, GL_STENCIL_TEST, GL_BLEND, GL_CULL_FACE };
            bool enabled[sizeof(disabled)/sizeof(disabled[0])];
            loopi(sizeof(disabled)/sizeof(disabled[0]))
            {
                enabled[i] = glIsEnabled(disabled[i]);
                if(enabled[i]) glDisable(disabled[i]);
            }
            glUseProgram_(programs.shadowdebugprogram);
            float layer = shadowdebuglayer();
            glUniform1f_(glGetUniformLocation_(programs.shadowdebugprogram, "shadowLayer"), layer);
            glUniform1f_(glGetUniformLocation_(programs.shadowdebugprogram, "shadowDebugScale"), ldrscale);
            glBindVertexArray_(particlevao());
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray_(oldvao);
            loopi(sizeof(disabled)/sizeof(disabled[0])) if(enabled[i]) glEnable(disabled[i]);
            optical.restore();
            glActiveTexture_(active);
        }

        void drawcollisiondebug()
        {
            if(!collisiondebugactive() || !gpuparticlecollisiondebug || drawtex || !ensurecollisiondebugprogram()) return;
            const ShaderPrograms &programs = shaderprograms();
            ProgramBindings previous(NUM_BINDINGS);
            GLint previousvao = 0;
            GLboolean depthwrite = GL_TRUE;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousvao);
            glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
            glDepthMask(GL_FALSE);
            glUseProgram_(programs.debugprogram);
            glUniformMatrix4fv_(programs.uniforms.debugview, 1, GL_FALSE, camprojmatrix.a.v);
            glUniform1f_(programs.uniforms.debugscale, ldrscale);
            bindbuffer(COUNTER_BINDING, COUNTERS);
            glBindVertexArray_(particlevao());
            glDrawArrays(GL_LINES, 0, MAX_COLLISION_EVENTS * 6);
            glBindVertexArray_(GLuint(previousvao));
            glDepthMask(depthwrite);
        }
    }
}
