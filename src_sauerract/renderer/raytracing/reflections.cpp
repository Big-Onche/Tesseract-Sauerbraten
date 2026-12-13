#include "../../engine/engine.h"
#include "internal.h"
#include "../lighting/deferred.h"
#include "../profiler.h"
#include "../renderer.h"

extern GlobalShaderParamState *getglobalparam(const char *name);
extern int tqaa, tqaaframe;
extern matrix4 tqaaprevscreenmatrix;
extern float hdrgamma;

#ifndef GL_MAP_PERSISTENT_BIT
#define GL_MAP_PERSISTENT_BIT 0x0040
#define GL_MAP_COHERENT_BIT 0x0080
#endif

VARFP(reflections, 0, 1, 1,
{
    updateenvmapreflections();
    if(!reflections)
    {
        renderer::raytracing::cleanupreflections();
        renderer::raytracing::require(renderer::raytracing::REFLECTIONS, false);
    }
    cleardeferredlightshaders();
});
VARFP(envmapreflections, 0, 1, 1, updateenvmapreflections());

void updateenvmapreflections()
{
    GLOBALPARAMF(envmapReflectionEnabled, float(reflections && envmapreflections));
}

namespace renderer
{
    namespace raytracing
    {
        namespace
        {
            enum Uniform
            {
                SCENE, MATRIX, CAMERA, FAR_PLANE, PIXEL_OFFSET, DEPTH_FORMAT, FIRST, LAST,
                LIT, SUN_COLOR, AMBIENT, CASCADE_MASK, CSM_MATRIX, CSM_TC, CSM_OFFSET, CSM_Z, ATLAS_SCALE,
                FULL_RT, ROUGH_SPEC, VIEW_PROJECTION, VIEWPORT, NEAR_PLANE, TRACE_TIME, PACKED_NORMAL,
                DEBUG, MOTION_VALID, PREVIOUS_SCREEN, DEBUG_LIGHT_SCALE, DEBUG_HDR_GAMMA,
                REFLECTION_SIZE, CHECKERBOARD, FRAME_PARITY, CURRENT_PROJECTION, PREVIOUS_PROJECTION, MATERIAL_RANGE, MATERIAL_TIME, LEGACY_SCALE,
                IGNORE_INTERSECTION_FLAGS, AVATAR_ACTIVE, AVATAR_WORLD, UNIFORM_COUNT
            };
            enum TraceProgram
            {
                BINDLESS_TRACE, COVERAGE_TRACE, BATCHED_TRACE, BATCH_SHADE,
                SSR_CLASSIFY, BINDLESS_FALLBACK, COVERAGE_FALLBACK, BATCHED_FALLBACK, FALLBACK_SHADE, TRACE_PROGRAMS
            };
            constexpr GLuint fallbackmaskunit = 4, receivermetadataunit = 5;
            constexpr int rayimagebytes = 32, maskbytes = 1;
            enum Counter
            {
                SOURCE_RAYS, SCREEN_RAYS, SCREEN_HITS, BVH_RAYS, ENVIRONMENT_RAYS, BVH_HITS, SCREEN_TAPS, SCREEN_REJECTED,
                TLAS_NODES, BLAS_NODES, BLAS_ENTRIES, BLAS_TRANSFORMS, BOUNDS_TESTS, TRIANGLE_TESTS, OPAQUE_CANDIDATES, CUTOUT_CANDIDATES,
                REJECTED_CUTOUTS, STACK_OVERFLOWS, STATIC_NODES, METADATA_ACCESSES, COVERAGE_SAMPLES, MATERIAL_RECONSTRUCTIONS,
                COUNTER_COUNT, WORK_COUNTER_COUNT = COUNTER_COUNT - TLAS_NODES,
                STACK_PEAK = COUNTER_COUNT + WORK_COUNTER_COUNT
            };
            enum StatsMode { TRAVERSAL_STATS = 1, MATERIAL_STATS = 2, STATS_MODES = 4 };
            // Scene updates can change the TLAS depth during a frame. Keep the shader independent of that depth.
            constexpr uint stackcapacity = 64;
            constexpr uint screenonlykey = 1u << 15;
            constexpr int skyunit = MATERIAL_TEXTURE_UNITS + 3, shadowunit = skyunit + 1, noiseunit = shadowunit + 1;
            constexpr int noisesize = 1024;
            enum SpatialDebug { SPATIAL_INPUT = 31, SPATIAL_OUTPUT, SPATIAL_DEPTH, SPATIAL_NORMAL, SPATIAL_ROUGHNESS, SPATIAL_COMPOSITION };
            const char *const noisepath = "sauerract/noise/bluenoise_hr.png";
            const char *const uniformnames[UNIFORM_COUNT] =
            {
                "rtSceneBase", "rtWorldMatrix", "rtCamera", "rtFarPlane", "rtPixelOffset", "rtDepthFormat", "rtFirstBatch", "rtLastBatch",
                "rtLit", "rtSunColor", "rtAmbient", "rtCascadeMask", "csmmatrix", "csmtc", "csmoffset", "csmz",
                "shadowatlasscale", "rtFullRT", "rtRoughSpec", "rtViewProjection", "rtViewport", "rtNearPlane",
                "rtTraceTime", "rtPackedNormal", "rtDebug", "rtMotionValid", "rtPreviousScreen", "rtDebugLightScale",
                "rtDebugHDRGamma", "rtReflectionSize", "rtCheckerboard", "rtFrameParity", "rtCurrentProjection", "rtPreviousProjection",
                "rtMaterialRange", "rtTime", "rtLegacyScale", "rtIgnoreIntersectionFlags", "rtAvatarActive", "rtAvatarWorld"
            };
            struct Program
            {
                GLuint name;
                GLint uniforms[UNIFORM_COUNT];
                uint ticket;
                bool attempted;
            };
            struct TracePrograms
            {
                Program regular[2][TRACE_PROGRAMS][2][2][2][2][STATS_MODES];
                Program profile[2][5][2][2][2][STATS_MODES];
            };
            TracePrograms traceprograms;
            Program checkerboardprograms[2][2][2];
            GLuint hitimages[3], fallbackmask, bluenoisetexture;
            int scratchwidth, scratchheight, receivermaxsamples;
            bool checked, available, receiversupported, bindlesssupported, bluenoisesupported, bluenoiseattempted;
            bool shaderpending;

            struct TraceState
            {
                GLuint result, reconstructedtexture, presentedtexture, compositiondebug, metadata, checkerboardraw[2], statsbuffer;
                int width, height, tracewidth, viewportwidth, viewportheight, frameparity, nextsample, debugmode;
                uint batches, presentedbatches, pendingkey, sampledkey, presentedkey, historykey, statsepoch, statsframe;
                uint64_t statsmode;
                uint preparedmaterials;
                TraceProgram tracemode, worldmode, presentedmode;
                int profilestage, presentedstage;
                bool hybrid, screenonly, presentedwide, statsavailable, presentedrough, presentedblue;
                bool presented, sampled, usebluenoise, historyvalid, temporal, upscaled;
                int historysamples, historydepthformat;
                matrix4 previousprojection;
                uint counts[STACK_PEAK + 1];
                uint *mappedstats;
                GLsync statsfence;
            };
            TraceState states[REFLECTION_SURFACES];
            typedef void (APIENTRYP BufferStorage)(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags);
            BufferStorage bufferstorage;
            PFNGLFENCESYNCPROC fencesync;
            PFNGLCLIENTWAITSYNCPROC pollsync;
            PFNGLDELETESYNCPROC deletesync;

            bool tracedebug(int mode)
            {
                return mode > 0 && mode <= 16;
            }

            bool checkerboarddebug(const TraceState &state)
            {
                return state.debugmode == 17 || state.debugmode == 18 || state.debugmode == 20 || state.debugmode == 21;
            }

            bool temporaldebug(const TraceState &state)
            {
                return state.debugmode >= 23 && state.debugmode < SPATIAL_INPUT;
            }

            void releasestats(TraceState &state)
            {
                if(state.statsfence) deletesync(state.statsfence);
                if(state.statsbuffer) glDeleteBuffers_(1, &state.statsbuffer);
                state.statsfence = NULL;
                state.statsbuffer = 0;
                state.mappedstats = NULL;
            }

            void resetreflectionstats()
            {
                for(TraceState &state : states)
                {
                    releasestats(state);
                    state.sampled = false;
                    state.nextsample = 0;
                }
            }

            void releasecheckerboard(TraceState &state)
            {
                if(state.checkerboardraw[0] || state.checkerboardraw[1]) glDeleteTextures(2, state.checkerboardraw);
                state.checkerboardraw[0] = state.checkerboardraw[1] = 0;
                state.frameparity = 0;
                state.historyvalid = false;
            }

            void releasefallbackmask()
            {
                if(fallbackmask) glDeleteTextures(1, &fallbackmask);
                fallbackmask = 0;
            }

            void releasetextures(TraceState &state)
            {
                if(state.result) glDeleteTextures(1, &state.result);
                if(state.metadata) glDeleteTextures(1, &state.metadata);
                releasecheckerboard(state);
                state.result = state.metadata = 0;
                state.width = state.height = state.tracewidth = state.viewportwidth = state.viewportheight = 0;
                state.presented = false;
            }

            void releasescratch()
            {
                if(hitimages[0] || hitimages[1] || hitimages[2]) glDeleteTextures(3, hitimages);
                memset(hitimages, 0, sizeof(hitimages));
                releasefallbackmask();
                scratchwidth = scratchheight = 0;
            }

            Program &traceprogram(TraceProgram kind, bool multisampled, bool rectangle, bool debug, bool bluenoise, int stats, int stage,
                                  bool receiver = false)
            {
                if(kind == COVERAGE_TRACE || kind == BATCHED_TRACE || kind == COVERAGE_FALLBACK || kind == BATCHED_FALLBACK)
                    rectangle = false; // The split shading program owns the shadow atlas sampler.
                if(stage > 0 && stage < 6)
                    return traceprograms.profile[kind == BINDLESS_FALLBACK][stage - 1][multisampled][rectangle][bluenoise][stats];
                return traceprograms.regular[receiver][kind][multisampled][rectangle][debug][bluenoise][stats];
            }

            bool pollreflectionprogram(Program &program)
            {
                if(!pollcomputeprogram(program.ticket, program.name))
                {
                    shaderpending |= program.ticket != 0;
                    return false;
                }
                program.attempted = true;
                if(!program.name) return false;
                loopi(UNIFORM_COUNT) program.uniforms[i] = glGetUniformLocation_(program.name, uniformnames[i]);
                return true;
            }

            bool load(TraceProgram kind, bool multisampled, bool rectangle, bool debug, bool bluenoise, int stats = 0, int stage = 0,
                      bool receiver = false)
            {
                Program &program = traceprogram(kind, multisampled, rectangle, debug, bluenoise, stats, stage, receiver);
                if(program.attempted) return program.name != 0;
                if(program.ticket) return pollreflectionprogram(program);
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/reflections.cfg")) return false;
                string profiledefine = "";
                if(stage > 0 && stage < 6) formatstring(profiledefine, "#define RT_REFLECTION_PROFILE_STAGE %d\n", stage);
                string traversaldefine = "";
                if(kind != SSR_CLASSIFY && kind != BATCH_SHADE && kind != FALLBACK_SHADE)
                    formatstring(traversaldefine, "#define RT_TRAVERSAL_STACK_WORDS %u\n", stackcapacity);
                const bool bindless = kind == BINDLESS_TRACE || kind == BINDLESS_FALLBACK;
                const bool shade = kind == BATCH_SHADE || kind == FALLBACK_SHADE;
                const bool classify = kind == SSR_CLASSIFY;
                defformatstring(command, "rtreflectionsource %d %d", classify, classify || bindless || shade);
                std::unique_ptr<char[]> source(executestr(command));
                if(!source || !source[0]) return false;
                const char *sources[] =
                {
                    "#version 430\n",
                    bindless ? "#extension GL_ARB_bindless_texture : require\n#extension GL_NV_gpu_shader5 : require\n"
                               "#define RT_REFLECTION_BINDLESS\n" : classify ? "" : "#define RT_REFLECTION_SPLIT\n",
                    kind == COVERAGE_TRACE || kind == COVERAGE_FALLBACK ? "#define RT_REFLECTION_COVERAGE\n" : "",
                    kind == BATCHED_TRACE || kind == BATCHED_FALLBACK ? "#define RT_REFLECTION_BATCHED\n" : "",
                    shade ? "#define RT_REFLECTION_SHADE\n" : "",
                    classify ? "#define RT_REFLECTION_CLASSIFY\n" : "",
                    kind >= BINDLESS_FALLBACK && kind <= BATCHED_FALLBACK ? "#define RT_REFLECTION_FALLBACK\n" : "",
                    kind == FALLBACK_SHADE ? "#define RT_REFLECTION_MASKED_SHADE\n" : "",
                    multisampled ? "#define RT_REFLECTION_MSAA\n" : "",
                    rectangle && (bindless || shade || classify) ? "#define RT_REFLECTION_RECT_SHADOW\n" : "",
                    debug ? "#define RT_REFLECTION_DEBUG\n" : "",
                    bluenoise ? "#define RT_REFLECTION_BLUE_NOISE\n" : "", stats ? "#define RT_REFLECTION_STATS\n" : "",
                    stats & TRAVERSAL_STATS ? "#define RT_REFLECTION_TRAVERSAL_STATS\n" : "",
                    stats & MATERIAL_STATS ? "#define RT_REFLECTION_MATERIAL_STATS\n" : "",
                    receiver ? "#define RT_REFLECTION_RECEIVER\n" : "", profiledefine, traversaldefine, source.get()
                };
                const char *const names[] =
                {
                    "Bindless RT-only reflections", "RT-only reflection coverage", "Batched RT-only reflections", "Reflection hit shading",
                    "Reflection SSR classification", "Bindless reflection RT fallback", "Reflection coverage RT fallback",
                    "Batched reflection RT fallback", "Reflection fallback hit shading"
                };
                program.ticket = queuecomputeprogram(names[kind], sources, sizeof(sources)/sizeof(sources[0]));
                program.attempted = false;
                return pollreflectionprogram(program);
            }

            bool loadcheckerboard(bool multisampled, bool debug, bool receiver)
            {
                Program &program = checkerboardprograms[receiver][multisampled][debug];
                if(program.attempted) return program.name != 0;
                if(program.ticket) return pollreflectionprogram(program);
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/checkerboard.cfg")) return false;
                const char *source = getalias("rtcheckerboardsource");
                if(!source || !*source) return false;
                const char *sources[] =
                {
                    "#version 430\n", multisampled ? "#define RT_REFLECTION_MSAA\n" : "",
                    debug ? "#define RT_CHECKERBOARD_DEBUG\n" : "", receiver ? "#define RT_REFLECTION_RECEIVER\n" : "", source
                };
                program.ticket = queuecomputeprogram(debug ? "Reflection checkerboard diagnostics" : "Reflection checkerboard reconstruction",
                                                     sources, sizeof(sources)/sizeof(sources[0]));
                program.attempted = false;
                return pollreflectionprogram(program);
            }

            void releasebluenoise()
            {
                if(bluenoisetexture) glDeleteTextures(1, &bluenoisetexture);
                bluenoisetexture = 0;
                bluenoiseattempted = false;
            }

            bool preparebluenoise()
            {
                if(bluenoiseattempted) return bluenoisetexture != 0;
                bluenoiseattempted = true;
                ImageData image;
                if(!loadimage(noisepath, image) || image.w != noisesize || image.h != noisesize || image.bpp != 4 ||
                   image.pitch != noisesize*4)
                {
                    conoutf(CON_WARN, "Could not load Candela Blue Noise (%s). Using hash sampling.", noisepath);
                    return false;
                }

                glGenTextures(1, &bluenoisetexture);
                if(!bluenoisetexture)
                {
                    conoutf(CON_WARN, "Could not allocate Candela Blue Noise. Using hash sampling.");
                    return false;
                }
                GLint previous;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
                glBindTexture(GL_TEXTURE_2D, bluenoisetexture);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                // Reflections use red. Lighting also uses the other ranks for 2D jitter and sky alias sampling.
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, noisesize, noisesize, 0, GL_RGBA, GL_UNSIGNED_BYTE, image.data);
                GLint uploadedwidth = 0;
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &uploadedwidth);
                glBindTexture(GL_TEXTURE_2D, previous);
                if(uploadedwidth == noisesize) return true;
                releasebluenoise();
                bluenoiseattempted = true;
                conoutf(CON_WARN, "Could not upload Candela Blue Noise. Using hash sampling.");
                return false;
            }

            void allocatetexture(GLuint &texture, GLenum format, int w, int h)
            {
                if(!texture) glGenTextures(1, &texture);
                if(!texture) return;
                glBindTexture(GL_TEXTURE_2D, texture);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                const GLenum external = format == GL_R8UI ? GL_RED_INTEGER :
                                        format == GL_RGBA32UI ? GL_RGBA_INTEGER : format == GL_RG32UI ? GL_RG_INTEGER : GL_RGBA;
                const GLenum type = format == GL_R8UI ? GL_UNSIGNED_BYTE : external == GL_RGBA ? GL_FLOAT : GL_UNSIGNED_INT;
                glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, external, type, NULL);
            }

            bool preparetextures(TraceState &state, ReflectionSurface surface, int w, int h, bool split, bool checkerboard)
            {
                const bool receiver = surface != REFLECTION_OPAQUE;
                const int packedwidth = checkerboard ? (w + 1)/2 : w;
                const int scratchimages = state.screenonly ? 0 : split ? 3 : state.hybrid ? 2 : 0;
                const bool needsmask = state.hybrid && !state.screenonly;
                const bool outputsizechanged = state.width != w || state.height != h;
                const bool viewportchanged = state.viewportwidth != vieww || state.viewportheight != viewh;
                const bool scratchsizechanged = scratchwidth != packedwidth || scratchheight != h;
                const bool scratchready = state.screenonly || (!scratchsizechanged && (hitimages[0] != 0) == (scratchimages != 0) &&
                                          (hitimages[2] != 0) == split && (fallbackmask != 0) == needsmask);
                if(state.result && (!receiver || state.metadata) && !viewportchanged && !outputsizechanged &&
                   (state.checkerboardraw[0] != 0) == checkerboard && scratchready) return true;

                if(outputsizechanged || viewportchanged)
                {
                    state.sampled = state.historyvalid = false;
                    if(state.statsfence) releasestats(state);
                    invalidatereflectiontemporal(surface);
                }
                if(!checkerboard) releasecheckerboard(state);
                if(!state.screenonly)
                {
                    if(!needsmask) releasefallbackmask();
                    for(int i = scratchimages; i < 3; ++i) if(hitimages[i])
                    {
                        glDeleteTextures(1, &hitimages[i]);
                        hitimages[i] = 0;
                    }
                }
                glActiveTexture_(GL_TEXTURE0 + skyunit);
                for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
                {
                    if(glerr) glerror(__FILE__, __LINE__, error);
                }
                if(!state.result || outputsizechanged) allocatetexture(state.result, GL_RGBA16F, w, h);
                if(receiver && (!state.metadata || outputsizechanged)) allocatetexture(state.metadata, GL_RG32UI, w, h);
                loopi(scratchimages) if(!hitimages[i] || scratchsizechanged)
                    allocatetexture(hitimages[i], GL_RGBA32UI, packedwidth, h);
                if(needsmask && (!fallbackmask || scratchsizechanged)) allocatetexture(fallbackmask, GL_R8UI, packedwidth, h);
                if(checkerboard && (!state.checkerboardraw[0] || outputsizechanged))
                    loopi(receiver ? 1 : 2) allocatetexture(state.checkerboardraw[i], GL_RGBA16F, packedwidth, h);
                glBindTexture(GL_TEXTURE_2D, 0);
                glActiveTexture_(GL_TEXTURE0);
                const GLenum error = glGetError();
                if(error != GL_NO_ERROR || !state.result || (receiver && !state.metadata) || (scratchimages && (!hitimages[0] || !hitimages[1])) ||
                   (split && !hitimages[2]) || (needsmask && !fallbackmask) ||
                   (checkerboard && (!state.checkerboardraw[0] || (!receiver && !state.checkerboardraw[1]))))
                {
                    releasetextures(state);
                    if(!state.screenonly) releasescratch();
                    return false;
                }
                state.width = w;
                state.height = h;
                state.tracewidth = packedwidth;
                if(!state.screenonly)
                {
                    scratchwidth = packedwidth;
                    scratchheight = h;
                }
                state.viewportwidth = vieww;
                state.viewportheight = viewh;
                return true;
            }

            void reconstructcheckerboard(TraceState &state, bool receiver, bool avatar, uint sampling, const matrix4 &projection,
                                         const vec2 &pixeloffset)
            {
                const Program &program = checkerboardprograms[receiver][msaasamples != 0][checkerboarddebug(state)];
                const GLint *locations = program.uniforms;
                const bool reuse = !receiver && state.historyvalid && state.historykey == sampling &&
                                   state.historysamples == msaasamples && state.historydepthformat == gdepthformat;
                glUseProgram_(program.name);
                glUniformMatrix4fv_(locations[MATRIX], 1, GL_FALSE, (receiver ? linearworldmatrix : worldmatrix).a.v);
                glUniformMatrix4fv_(locations[CURRENT_PROJECTION], 1, GL_FALSE, projection.a.v);
                if(reuse) glUniformMatrix4fv_(locations[PREVIOUS_PROJECTION], 1, GL_FALSE, state.previousprojection.a.v);
                glUniform3fv_(locations[CAMERA], 1, camera1->o.v);
                glUniform1f_(locations[NEAR_PLANE], nearplane);
                glUniform1f_(locations[FAR_PLANE], float(farplane));
                glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
                glUniform2i_(locations[VIEWPORT], state.viewportwidth, state.viewportheight);
                glUniform1i_(locations[DEPTH_FORMAT], gdepthformat);
                glUniform1i_(locations[FRAME_PARITY], state.frameparity);
                glUniform1i_(locations[AVATAR_ACTIVE], avatar);
                glUniform1i_(locations[MOTION_VALID], reuse);
                glUniform1i_(locations[DEBUG], state.debugmode);
                glActiveTexture_(GL_TEXTURE0);
                glBindSampler_(0, 0);
                glBindTexture(GL_TEXTURE_2D, state.checkerboardraw[receiver ? 0 : state.frameparity]);
                glActiveTexture_(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, reuse ? state.checkerboardraw[state.frameparity ^ 1] : 0);
                glBindImageTexture_(0, state.result, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
                glDispatchCompute_((state.width + 15)/16, (state.height + 15)/16, 1);
                glMemoryBarrier_(GL_TEXTURE_FETCH_BARRIER_BIT);
                glBindTexture(GL_TEXTURE_2D, 0);
                glActiveTexture_(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, 0);
                state.previousprojection = projection;
                state.historykey = sampling;
                state.historysamples = msaasamples;
                state.historydepthformat = gdepthformat;
                state.historyvalid = true;
                state.frameparity ^= 1;
            }

            uint64_t worktotal(const TraceState &state, Counter counter)
            {
                return state.counts[counter] + (uint64_t(state.counts[counter + WORK_COUNTER_COUNT]) << 32);
            }

            bool samplestats(TraceState &state, ReflectionSurface surface, bool enabled)
            {
                if(state.statsfence)
                {
                    GLenum status = pollsync(state.statsfence, 0, 0);
                    if(status == GL_TIMEOUT_EXPIRED) return false;
                    deletesync(state.statsfence);
                    state.statsfence = NULL;
                    if(status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED)
                    {
                        memcpy(state.counts, state.mappedstats, sizeof(state.counts));
                        state.sampled = true;
                        state.sampledkey = state.pendingkey;
                        if(state.sampledkey == state.statsepoch)
                        {
                            using namespace profiling;
                            if(surface != REFLECTION_OPAQUE)
                            {
                                const bool water = surface == REFLECTION_WATER;
                                if(state.counts[SCREEN_RAYS])
                                    record(state.statsframe, water ? RT_WATER_SSR_SUCCESS : RT_GLASS_SSR_SUCCESS,
                                           100.0*state.counts[SCREEN_HITS]/state.counts[SCREEN_RAYS]);
                                if(state.hybrid)
                                    record(state.statsframe, water ? RT_WATER_FALLBACK_RAYS : RT_GLASS_FALLBACK_RAYS, state.counts[BVH_RAYS]);
                            }
                            else
                            {
                                if(state.hybrid)
                                {
                                    const double rays = state.counts[SCREEN_RAYS];
                                    record(state.statsframe, RT_SSR_RAYS, rays);
                                    record(state.statsframe, RT_SSR_HITS, state.counts[SCREEN_HITS]);
                                    if(rays)
                                    {
                                        record(state.statsframe, RT_SSR_SUCCESS, 100.0*state.counts[SCREEN_HITS]/rays);
                                        record(state.statsframe, RT_SSR_TAPS, state.counts[SCREEN_TAPS]/rays);
                                    }
                                    if(state.tracemode != BATCHED_TRACE) record(state.statsframe, RT_FALLBACK_RAYS, state.counts[BVH_RAYS]);
                                }
                                if(state.counts[BVH_RAYS])
                                {
                                    const double rays = state.counts[BVH_RAYS];
                                    record(state.statsframe, RT_STATIC_NODES, worktotal(state, STATIC_NODES)/rays);
                                    record(state.statsframe, RT_INSTANCE_NODES, (worktotal(state, TLAS_NODES) + worktotal(state, BLAS_NODES))/rays);
                                    record(state.statsframe, RT_AABB_TESTS, worktotal(state, BOUNDS_TESTS)/rays);
                                    record(state.statsframe, RT_TRIANGLE_TESTS, worktotal(state, TRIANGLE_TESTS)/rays);
                                    record(state.statsframe, RT_BLAS_ENTRIES, worktotal(state, BLAS_ENTRIES)/rays);
                                }
                            }
                        }
                    }
                    else releasestats(state);
                }
                if(!enabled ||
                   (state.statsepoch == state.pendingkey && totalmillis < state.nextsample) ||
                   !bufferstorage || !glMapBufferRange_ ||
                   !fencesync || !pollsync || !deletesync) return false;
                state.nextsample = totalmillis + 200;
                if(!state.statsbuffer)
                {
                    glGenBuffers_(1, &state.statsbuffer);
                    if(!state.statsbuffer) return false;
                    const GLbitfield flags = GL_MAP_READ_BIT | GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, state.statsbuffer);
                    bufferstorage(GL_SHADER_STORAGE_BUFFER, sizeof(state.counts), NULL, flags);
                    state.mappedstats = static_cast<uint *>(glMapBufferRange_(GL_SHADER_STORAGE_BUFFER, 0, sizeof(state.counts), flags));
                    if(!state.mappedstats)
                    {
                        releasestats(state);
                        return false;
                    }
                }
                memset(state.mappedstats, 0, sizeof(state.counts));
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING_COUNT, state.statsbuffer);
                state.pendingkey = state.statsepoch;
                state.statsframe = profiling::recordingframe;
                return true;
            }
        }

        VARFP(rtreflections, 0, 0, 1,
        {
            if(!rtreflections)
            {
                cleanupreflections();
                require(REFLECTIONS, false);
            }
            cleardeferredlightshaders();
        });
        VARFP(rtreflectionwater, 0, 1, 1,
        {
            if(!rtreflectionwater)
            {
                releasetextures(states[REFLECTION_WATER]);
                releasestats(states[REFLECTION_WATER]);
                resetreflectiontemporal(REFLECTION_WATER);
            }
        });
        VARFP(rtreflectionglass, 0, 1, 1,
        {
            if(!rtreflectionglass)
            {
                releasetextures(states[REFLECTION_GLASS]);
                releasestats(states[REFLECTION_GLASS]);
                resetreflectiontemporal(REFLECTION_GLASS);
            }
        });
        VARP(rtreflectionunlit, 0, 0, 1);
        VARP(rtreflectionhybrid, 0, 1, 1);
        VARP(rtreflectionfullrt, 0, 0, 1);
        VAR(rtreflectionrough, 0, 0, 1);
        FVARFP(rtreflectionresolution, 0.25f, 0.5f, 1.0f,
        {
            for(TraceState &state : states)
            {
                releasetextures(state);
                if(state.statsfence) releasestats(state);
                state.batches = 0;
                state.sampled = false;
            }
            releasescratch();
            resetreflectiontemporal();
            resetreflectionupscale();
            resetreflectioncompositiondebug();
        });
        VARP(rtreflectionupscale, 0, 0, 1);
        VAR(rtreflectionprofilestage, 0, 0, 6);
        VAR(rtreflectionprofilefixedseed, 0, 0, 1);
        VARFP(rtreflectionstats, 0, 0, 1, resetreflectionstats());
        VARFP(rtreflectionmaterialstats, 0, 0, 1, resetreflectionstats());
        VARFP(rtreflectioncheckerboard, 0, 1, 1,
        {
            invalidatereflectionhistory();
            if(!rtreflectioncheckerboard)
            {
                for(TraceState &state : states)
                {
                    releasecheckerboard(state);
                    state.presented = state.sampled = false;
                    if(state.statsfence) releasestats(state);
                }
            }
        });
        VARP(rtreflectionbluenoise, 0, 0, 1);
        VAR(rtreflectiondebug, 0, 0, SPATIAL_COMPOSITION);
        VAR(rtreflectiondebugbvh, 0, 0, 1);

        static bool reflectionhitlighting(int mode)
        {
            return !rtreflectionunlit || mode == 7 || mode == 8 || mode == 11 || mode == 13 || mode == 14;
        }

        static bool shouldupscale(const TraceState &state)
        {
            return rtreflectionupscale && rtreflectionresolution < 1.0f && state.width <= vieww && state.height <= viewh &&
                   (state.width < vieww || state.height < viewh);
        }

        static bool preparetransparentupscale(ReflectionSurface surface)
        {
            const char *const watershaders[] = { "waterrtupscale", "waterrtupscalecaustics", "waterfallrtupscale" };
            const char *const glassshaders[] = { "glassrtupscale" };
            const char *const *names = surface == REFLECTION_WATER ? watershaders : glassshaders;
            const int count = surface == REFLECTION_WATER ? sizeof(watershaders)/sizeof(watershaders[0]) : 1;
            bool ready = true;
            loopi(count) if(!queuedeferredshader(names[i])) ready = false;
            return ready;
        }

        bool reflectionsupported()
        {
            if(!reflections || !rtreflections || !supported() || !hasCompute || !glGenSamplers_ || !glBindSampler_ ||
               !glSamplerParameteri_ || !glDeleteSamplers_) return false;
            if(!checked)
            {
                GLint units = 0, bindings = 0, blocks = 0;
                glGetIntegerv(GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS, &units);
                glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
                available = units > shadowunit && hwtexunits >= 18 &&
                            bindings > MATERIAL_BINDING_COUNT && blocks >= BUFFER_COUNT + 2;
                bluenoisesupported = units > noiseunit;
                receiversupported = units > int(reflectionreceiverunit) && glClearBufferuiv_ && glBlitFramebuffer_;
                if(receiversupported) glGetIntegerv(GL_MAX_INTEGER_SAMPLES, &receivermaxsamples);
                // ARB_bindless_texture alone requires dynamically uniform sampler selection.
                bindlesssupported = bindings > REFLECTION_HANDLE_BINDING && blocks >= BUFFER_COUNT + 3 &&
                                    SDL_GL_ExtensionSupported("GL_ARB_bindless_texture") && SDL_GL_ExtensionSupported("GL_NV_gpu_shader5");
                checked = true;
                bufferstorage = glversion >= 440 || SDL_GL_ExtensionSupported("GL_ARB_buffer_storage")
                    ? reinterpret_cast<BufferStorage>(SDL_GL_GetProcAddress("glBufferStorage")) : NULL;
                fencesync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
                pollsync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
                deletesync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
            }
            return available;
        }

        bool transparentreflectionenabled(ReflectionSurface surface)
        {
            return !drawtex && !rtreflectiondebug && (surface == REFLECTION_WATER ? rtreflectionwater : rtreflectionglass) &&
                   reflectionsupported() && receiversupported && msaasamples <= receivermaxsamples;
        }

        bool reflectionsneedscene()
        {
            if(pbrspecularscale <= 0.0f || !reflectionsupported()) return false;
            return !rtreflectionhybrid || rtreflectionfullrt || tracedebug(rtreflectiondebug) || !isthirdperson() ||
                   transparentreflectionenabled(REFLECTION_WATER) || transparentreflectionenabled(REFLECTION_GLASS);
        }

        bool opaquereflectionsneedcsm()
        {
            const TraceState &state = states[REFLECTION_OPAQUE];
            // Screen-space hits use the same direct shadow lookup as world hits.
            return state.batches && reflectionhitlighting(state.debugmode);
        }

        void skiptransparentreflection(ReflectionSurface surface)
        {
            TraceState &state = states[surface];
            state.presented = false;
            state.batches = 0;
            invalidatereflectiontemporal(surface);
        }

        bool preparereflections(ReflectionSurface surface)
        {
            TraceState &state = states[surface];
            const bool receiver = surface != REFLECTION_OPAQUE;
            auto fail = [&]()
            {
                state.historyvalid = false;
                invalidatereflectiontemporal(surface);
                if(!receiver)
                {
                    resetreflectionupscale();
                    resetreflectioncompositiondebug();
                }
                return false;
            };
            state.presented = false;
            state.batches = 0;
            if(!(receiver ? transparentreflectionenabled(surface) : reflectionsupported()) ||
               pbrspecularscale <= 0.0f || vieww <= 0 || viewh <= 0) return fail();
            const bool multisampled = msaasamples != 0, rectangle = reflectionshadowatlasrect();
            state.debugmode = receiver ? 0 : rtreflectiondebug;
            if(!receiver && state.debugmode != SPATIAL_COMPOSITION) resetreflectioncompositiondebug();
            const bool debug = tracedebug(state.debugmode);
            state.hybrid = rtreflectionhybrid && !(debug && rtreflectiondebugbvh);
            const bool canscreenonly = state.hybrid && !receiver && !debug;
            // First-person models use world rays because their projection differs from the scene's.
            const bool wantworld = !canscreenonly || rtreflectionfullrt || !isthirdperson();
            const bool requestblue = rtreflectionbluenoise && bluenoisesupported && candelabluenoisetexture();
            const int w = max(1, int(ceilf(vieww * rtreflectionresolution))), h = max(1, int(ceilf(viewh * rtreflectionresolution)));
            shaderpending = false;
            bool screenready = true;
            if(state.hybrid)
            {
                state.usebluenoise = requestblue && load(SSR_CLASSIFY, multisampled, rectangle, debug, true, false, 0, receiver);
                screenready = !shaderpending && (state.usebluenoise || load(SSR_CLASSIFY, multisampled, rectangle, debug, false, 0, 0,
                                                                            receiver));
            }
            auto loadtrace = [&](TraceProgram kind)
            {
                shaderpending = false;
                static const TraceProgram fallback[] = { BINDLESS_FALLBACK, COVERAGE_FALLBACK, BATCHED_FALLBACK };
                state.worldmode = state.hybrid ? fallback[kind] : kind;
                if(state.hybrid) return load(state.worldmode, multisampled, rectangle, debug, false);
                state.usebluenoise = requestblue && load(state.worldmode, multisampled, rectangle, debug, true, false, 0, receiver);
                if(shaderpending) return false;
                return state.usebluenoise || load(state.worldmode, multisampled, rectangle, debug, false, false, 0, receiver);
            };

            uint count = 1;
            state.tracemode = BINDLESS_TRACE;
            const bool bindlessready = wantworld && bindlesssupported && loadtrace(state.tracemode);
            const bool bindlesspending = wantworld && bindlesssupported && !bindlessready && shaderpending;
            // These passes depend on the view layout. Submit them while the geometry and material tables are still pending.
            if(wantworld && !bindlesssupported)
            {
                loadtrace(COVERAGE_TRACE);
                load(state.hybrid ? FALLBACK_SHADE : BATCH_SHADE, multisampled, rectangle, debug, false);
            }
            const bool checkerboard = rtreflectioncheckerboard && !debug && (w > 1 || h > 1) &&
                                      loadcheckerboard(multisampled, checkerboarddebug(state), receiver);
            const bool wanttemporal = !state.debugmode || temporaldebug(state) || state.debugmode >= SPATIAL_INPUT;
            if(wanttemporal) queuereflectiontemporal(surface, temporaldebug(state));
            if(!screenready) return fail();

            auto prepareworld = [&]()
            {
                if(!wantworld || bindlesspending) return false;
                const TraceState &opaque = states[REFLECTION_OPAQUE];
                if((!receiver || !opaque.presented || opaque.preparedmaterials != materialgeneration()) &&
                   !preparereflectionmaterials()) return false;
                if(bindlessready && preparebindlessmaterials()) return true;
                state.tracemode = COVERAGE_TRACE;
                if(!preparecoveragematerials())
                {
                    // Transparent reflections require scene-wide coverage in a single traversal.
                    if(receiver) return false;
                    state.tracemode = BATCHED_TRACE;
                }
                bool worldready = loadtrace(state.tracemode);
                if(!worldready && !shaderpending && state.tracemode == COVERAGE_TRACE && !receiver)
                {
                    state.tracemode = BATCHED_TRACE;
                    worldready = loadtrace(state.tracemode);
                }
                const bool shadeready = load(state.hybrid ? FALLBACK_SHADE : BATCH_SHADE, multisampled, rectangle, debug, false);
                if(!worldready || !shadeready) return false;
                count = preparereflectionbatches();
                return count != 0;
            };
            state.screenonly = !prepareworld();
            if(state.screenonly)
            {
                if(!canscreenonly) return fail();
                state.tracemode = BINDLESS_TRACE;
                count = 1;
            }

            const bool split = state.tracemode != BINDLESS_TRACE;
            if(!preparetextures(state, surface, w, h, split, checkerboard) &&
               (!checkerboard || !preparetextures(state, surface, w, h, split, false))) return fail();
            if(!state.checkerboardraw[0] && state.debugmode >= 17 && state.debugmode <= 22) state.debugmode = 0;
            state.upscaled = receiver && shouldupscale(state) && preparetransparentupscale(surface);
            if(!receiver && !shouldupscale(state)) resetreflectionupscale();
            state.profilestage = 0;
            if(!state.screenonly && !receiver && !state.debugmode && rtreflectionprofilestage &&
               ((state.hybrid && rtreflectionprofilestage == 6) ||
                (!split && load(state.worldmode, multisampled, rectangle, false, !state.hybrid && state.usebluenoise, false,
                                rtreflectionprofilestage))))
                state.profilestage = rtreflectionprofilestage;
            state.temporal = wanttemporal && preparereflectiontemporal(surface, state.width, state.height, temporaldebug(state));
            if(!state.temporal)
            {
                invalidatereflectiontemporal(surface);
                if(temporaldebug(state))
                {
                    state.debugmode = 0;
                    state.temporal = preparereflectiontemporal(surface, state.width, state.height, false);
                }
            }
            state.batches = count;
            state.preparedmaterials = materialgeneration();
            return true;
        }

        bool reflectionspending()
        {
            return states[REFLECTION_OPAQUE].batches != 0;
        }

        void invalidatereflectionhistory()
        {
            for(TraceState &state : states) state.historyvalid = false;
            invalidatereflectiontemporal();
        }

        bool tracereflections(ReflectionSurface surface, unsigned int receivertexture, const matrix4 *avatarworld)
        {
            TraceState &state = states[surface];
            const bool receiver = surface != REFLECTION_OPAQUE;
            if(!state.batches || (receiver && !receivertexture)) return false;
            // Particle updates can publish a scene between G-buffer preparation and reflection tracing.
            if(!state.screenonly && (state.preparedmaterials != materialgeneration() || !prepare()) && !preparereflections(surface)) return false;
            const bool multisampled = msaasamples != 0, rectangle = reflectionshadowatlasrect();
            const bool split = state.tracemode != BINDLESS_TRACE;
            const GLuint inputs[] = { msaasamples ? msdepthtex : gdepthtex, msaasamples ? msnormaltex : gnormaltex,
                                       msaasamples ? mscolortex : gcolortex };
            const GLenum target = msaasamples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            const GLuint avatarguide = avatarworld ? reflectionavatarguide(multisampled) : 0;
            const bool checkerboard = state.checkerboardraw[0] != 0;
            const bool upscale = !receiver && shouldupscale(state);
            const vec2 pixeloffset = msaasamples && !msaapositions.empty() ? msaapositions[0] : vec2(0.5f, 0.5f);
            GLint previousprogram = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &previousprogram);

            const bool lit = reflectionhitlighting(state.debugmode);
            const bool fullrt = state.hybrid && !state.screenonly && (receiver || rtreflectionfullrt != 0);
            const bool rough = rtreflectionrough != 0;
            const uint sampling = uint(state.tracemode) | (uint(state.hybrid) << 2) | (uint(fullrt) << 3) | (uint(rough) << 4) |
                                  (uint(state.usebluenoise) << 5) | (uint(lit) << 6) | (uint(checkerboard) << 7) |
                                  (state.screenonly ? screenonlykey : 0u) |
                                  (uint(state.profilestage) << 27) | (uint(rtreflectionprofilefixedseed) << 30);
            const uint settings = sampling | (uint(state.temporal) << 8) | (uint(msaasamples) << 9) | (uint(gdepthformat) << 17);
            using namespace profiling;
            const bool hasstatic = staticgeometrybytes() != 0, hasinstances = instancetraversalactive();
            const uint64_t profilesettings = settings | (uint64_t(reflectionwideblases()) << 31) | (uint64_t(hasstatic) << 35) |
                                              (uint64_t(hasinstances) << 36);
            if(!receiver)
            {
                const uint64_t toggles = (uint64_t(rtreflectionwater) << 37) | (uint64_t(rtreflectionglass) << 38) |
                                         (uint64_t(upscale) << 41);
                reflectionsettings(profilesettings | toggles, state.viewportwidth, state.viewportheight, state.width, state.height);
            }
            const int statsmode = (rtreflectionstats ? TRAVERSAL_STATS : 0) | (rtreflectionmaterialstats ? MATERIAL_STATS : 0);
            const uint64_t countersmode = profilesettings | (uint(state.debugmode) << 21) | (uint64_t(statsmode) << 39);
            if(state.statsmode != countersmode)
            {
                state.statsmode = countersmode;
                ++state.statsepoch;
            }
            const bool debug = tracedebug(state.debugmode);
            const bool worldblue = !state.hybrid && state.usebluenoise, worldreceiver = receiver && !state.hybrid;
            state.statsavailable = statsmode && bufferstorage && glMapBufferRange_ && fencesync && pollsync && deletesync &&
                                   (state.screenonly ||
                                    load(state.worldmode, multisampled, rectangle, debug, worldblue, statsmode, state.profilestage, worldreceiver)) &&
                                   (!state.hybrid ||
                                    load(SSR_CLASSIFY, multisampled, rectangle, debug, state.usebluenoise, TRAVERSAL_STATS, 0, receiver));
            const bool collect = samplestats(state, surface, state.statsavailable);
            const Program &world = traceprogram(state.worldmode, multisampled, rectangle, debug, worldblue, collect ? statsmode : 0,
                                                state.profilestage, worldreceiver);
            static const Pass totalpasses[2][2] =
            {
                { RT_REFLECTION_TOTAL, RT_REFLECTION_TOTAL_CHECKERBOARD },
                { RT_REFLECTION_TOTAL_TEMPORAL, RT_REFLECTION_TOTAL_CHECKERBOARD_TEMPORAL }
            };
            const Pass totalpass = totalpasses[state.temporal][checkerboard];
            Pass worldpass = state.hybrid ? RT_REFLECTION_FALLBACK : split ? RT_REFLECTION_TRACE : RT_REFLECTION_TRACE_SHADE;
            if(state.profilestage == 2)
            {
                worldpass = RT_REFLECTION_GEOMETRY;
                if(!hasinstances) worldpass = RT_REFLECTION_GEOMETRY_STATIC;
                else if(!hasstatic) worldpass = RT_REFLECTION_GEOMETRY_DYNAMIC;
            }
            const Pass tracepass = state.screenonly ? RT_REFLECTION_SSR : state.hybrid ? RT_REFLECTION_HYBRID_TRACE : worldpass;
            if(collect && !state.debugmode && !receiver)
            {
                track(totalpass);
                track(tracepass);
                if(state.hybrid)
                {
                    track(RT_REFLECTION_SSR);
                    if(!state.screenonly) track(worldpass);
                }
                if(split) track(RT_REFLECTION_SHADE);
                if(checkerboard) track(RT_REFLECTION_RECONSTRUCT);
                if(state.temporal) track(RT_REFLECTION_TEMPORAL);
                if(upscale) track(RT_REFLECTION_UPSCALE);
            }
            if(state.hybrid && !receiver && !state.screenonly)
            {
                const double tracepixels = double(state.tracewidth) * state.height;
                record(track(RT_FALLBACK_MASK_VRAM), RT_FALLBACK_MASK_VRAM, tracepixels*maskbytes/1024.0);
                record(track(RT_FALLBACK_RAY_VRAM), RT_FALLBACK_RAY_VRAM, tracepixels*rayimagebytes/1024.0);
            }
            const bool timed = !receiver && !state.debugmode && !collect;
            const int totalscope = timed && recordingframe ? begin(totalpass) : -1;
            const int allscope = !state.debugmode && recordingframe ? begin(RT_REFLECTION_ALL) : -1;
            const Pass receiverpass = surface == REFLECTION_WATER ? RT_REFLECTION_WATER : RT_REFLECTION_GLASS;
            const int receiverscope = receiver && recordingframe ? begin(receiverpass) : -1;
            loopi(3)
            {
                glActiveTexture_(GL_TEXTURE0 + MATERIAL_TEXTURE_UNITS + i);
                glBindTexture(target, inputs[i]);
            }
            if(receiver || avatarguide)
            {
                glActiveTexture_(GL_TEXTURE0 + reflectionreceiverunit);
                glBindSampler_(reflectionreceiverunit, 0);
                glBindTexture(target, receiver ? receivertexture : avatarguide);
            }
            glActiveTexture_(GL_TEXTURE0 + skyunit);
            glBindTexture(GL_TEXTURE_CUBE_MAP, lookupenvmap(EMID_SKY));
            if(state.usebluenoise)
            {
                glActiveTexture_(GL_TEXTURE0 + noiseunit);
                glBindSampler_(noiseunit, 0);
                glBindTexture(GL_TEXTURE_2D, bluenoisetexture);
            }

            int cascades = 0;
            const uint cascademask = lit || rough ? bindreflectionshadowinputs(shadowunit, cascades, lit) : 0;
            const float *ambient = lit || rough ? getglobalparam("lightscale")->fval : NULL;
            const float scale = ambient ? 1.0f/ambient[3] : 1.0f;
            auto bindprogram = [&](const Program &active)
            {
                const GLint *locations = active.uniforms;
                glUseProgram_(active.name);
                if(locations[MATERIAL_TIME] >= 0 || locations[LEGACY_SCALE] >= 0 || locations[IGNORE_INTERSECTION_FLAGS] >= 0)
                    bindmaterialstate(locations[MATERIAL_TIME], locations[LEGACY_SCALE], locations[IGNORE_INTERSECTION_FLAGS]);
                glUniform1i_(locations[LIT], lit);
                glUniform1i_(locations[PACKED_NORMAL], usepacknorm());
                if(locations[REFLECTION_SIZE] >= 0)
                {
                    glUniform2i_(locations[REFLECTION_SIZE], state.width, state.height);
                    glUniform1i_(locations[CHECKERBOARD], checkerboard);
                    glUniform1i_(locations[FRAME_PARITY], state.frameparity);
                }
                if(locations[VIEWPORT] >= 0) glUniform2i_(locations[VIEWPORT], state.viewportwidth, state.viewportheight);
                glUniform1i_(locations[AVATAR_ACTIVE], avatarguide != 0);
                if(avatarguide) glUniformMatrix4fv_(locations[AVATAR_WORLD], 1, GL_FALSE, avatarworld->a.v);
                if(locations[MATRIX] >= 0) glUniformMatrix4fv_(locations[MATRIX], 1, GL_FALSE, (receiver ? linearworldmatrix : worldmatrix).a.v);
                if(locations[CAMERA] >= 0) glUniform3fv_(locations[CAMERA], 1, camera1->o.v);
                if(locations[FAR_PLANE] >= 0) glUniform1f_(locations[FAR_PLANE], float(farplane));
                if(locations[PIXEL_OFFSET] >= 0) glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
                if(locations[DEPTH_FORMAT] >= 0) glUniform1i_(locations[DEPTH_FORMAT], gdepthformat);
                if(locations[VIEW_PROJECTION] >= 0) glUniformMatrix4fv_(locations[VIEW_PROJECTION], 1, GL_FALSE, camprojmatrix.a.v);
                if(locations[NEAR_PLANE] >= 0) glUniform1f_(locations[NEAR_PLANE], nearplane);
                // A negative mode lets SSR present its result without a world-ray scratch target.
                if(locations[FULL_RT] >= 0) glUniform1i_(locations[FULL_RT], state.screenonly ? -1 : int(fullrt));
                if(locations[ROUGH_SPEC] >= 0) glUniform1i_(locations[ROUGH_SPEC], rough);
                if(locations[TRACE_TIME] >= 0)
                    glUniform1f_(locations[TRACE_TIME], rtreflectionprofilefixedseed ? 1.0f : float(totalmillis)*0.001f);
                if(tracedebug(state.debugmode))
                {
                    glUniform1i_(locations[DEBUG], state.debugmode);
                    if(state.debugmode == 16) glUniform1f_(locations[DEBUG_HDR_GAMMA], hdrgamma);
                    const bool motionvalid = state.debugmode == 5 && tqaa && tqaaframe > 0;
                    glUniform1i_(locations[MOTION_VALID], motionvalid);
                    if(motionvalid) glUniformMatrix4fv_(locations[PREVIOUS_SCREEN], 1, GL_FALSE, tqaaprevscreenmatrix.a.v);
                }
                if(ambient) glUniform3f_(locations[AMBIENT], ambient[0]*scale, ambient[1]*scale, ambient[2]*scale);
                glUniform1i_(locations[CASCADE_MASK], cascademask);
                if(lit)
                {
                    const float *sun = getglobalparam("sunlightcolor")->fval;
                    glUniform3f_(locations[SUN_COLOR], sun[0]*scale, sun[1]*scale, sun[2]*scale);
                    if(state.debugmode == 14) glUniform1f_(locations[DEBUG_LIGHT_SCALE], ambient[3]);
                }
                if(cascademask)
                    uploadreflectionshadowuniforms({ locations[CSM_MATRIX], locations[CSM_TC], locations[CSM_OFFSET],
                                                     locations[CSM_Z], locations[ATLAS_SCALE] }, cascades);
            };

            const GLuint output = checkerboard ? state.checkerboardraw[receiver ? 0 : state.frameparity] : state.result;
            glBindImageTexture_(0, output, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            if(receiver) glBindImageTexture_(receivermetadataunit, state.metadata, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RG32UI);
            const int scratchimages = state.screenonly ? 0 : split ? 3 : state.hybrid ? 2 : 0;
            auto dispatch = [&]() { glDispatchCompute_((state.tracewidth + 15)/16, (state.height + 15)/16, 1); };
            // Order image writes to targets reused across frames after earlier reads of those targets.
            glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
            {
                profiling::Scope timer(tracepass, timed);
                if(state.hybrid)
                {
                    {
                        profiling::Scope ssrtimer(RT_REFLECTION_SSR, timed && !state.screenonly);
                        if(!state.screenonly)
                        {
                            loopi(2) glBindImageTexture_(1 + i, hitimages[i], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32UI);
                            glBindImageTexture_(fallbackmaskunit, fallbackmask, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8UI);
                        }
                        bindprogram(traceprogram(SSR_CLASSIFY, multisampled, rectangle, debug, state.usebluenoise,
                                                 collect ? TRAVERSAL_STATS : 0, 0, receiver));
                        dispatch();
                    }
                    if(!state.screenonly)
                    {
                        // Make the mask and saved rays visible to fallback. Sampled counters share an SSBO.
                        glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | (collect ? GL_SHADER_STORAGE_BARRIER_BIT : 0));
                        glBindImageTexture_(fallbackmaskunit, fallbackmask, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8UI);
                    }
                }
                if(!state.screenonly)
                {
                    profiling::Scope rttimer(worldpass, timed && state.hybrid);
                    loopi(scratchimages)
                        glBindImageTexture_(1 + i, hitimages[i], 0, GL_FALSE, 0, split ? GL_READ_WRITE : GL_READ_ONLY, GL_RGBA32UI);
                    bindprogram(world);
                    bindscene(world.uniforms[SCENE]);
                    if(state.tracemode == BATCHED_TRACE)
                    {
                        bindreflectionmaterials();
                        for(uint batch = 0; batch < state.batches; ++batch)
                        {
                            if(batch) glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | (collect ? GL_SHADER_STORAGE_BARRIER_BIT : 0));
                            bindreflectionbatch(world.uniforms[MATERIAL_RANGE], batch);
                            glUniform1i_(world.uniforms[FIRST], batch == 0);
                            glUniform1i_(world.uniforms[LAST], batch + 1 == state.batches);
                            dispatch();
                        }
                    }
                    else
                    {
                        if(split) bindcoveragematerials();
                        else bindbindlessmaterials();
                        dispatch();
                    }
                }
                GLbitfield barriers = split ? GL_SHADER_IMAGE_ACCESS_BARRIER_BIT : GL_TEXTURE_FETCH_BARRIER_BIT;
                if(collect) barriers |= GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT;
                glMemoryBarrier_(barriers);
            }
            if(split)
            {
                profiling::Scope timer(RT_REFLECTION_SHADE, timed);
                const Program &shade = traceprogram(state.hybrid ? FALLBACK_SHADE : BATCH_SHADE, multisampled, rectangle,
                                                    debug, false, false, 0);
                bindprogram(shade);
                if(state.tracemode == COVERAGE_TRACE) bindreflectionmaterials();
                // Each pixel belongs to one shading batch. Scratch is read-only throughout shading.
                for(uint batch = 0; batch < state.batches; ++batch)
                {
                    bindreflectionbatch(shade.uniforms[MATERIAL_RANGE], batch);
                    dispatch();
                }
                glMemoryBarrier_(GL_TEXTURE_FETCH_BARRIER_BIT);
            }
            else if(!state.screenonly) glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, REFLECTION_HANDLE_BINDING, 0);
            if(cascademask) glBindSampler_(shadowunit, 0);
            if(state.usebluenoise)
            {
                glActiveTexture_(GL_TEXTURE0 + noiseunit);
                glBindTexture(GL_TEXTURE_2D, 0);
            }
            if(collect)
            {
                state.statsfence = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                if(!state.statsfence) releasestats(state);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING_COUNT, 0);
            }
            matrix4 projection;
            if(checkerboard || state.temporal) projection.muld(nojittermatrix, cammatrix);
            if(checkerboard)
            {
                profiling::Scope timer(RT_REFLECTION_RECONSTRUCT, timed);
                reconstructcheckerboard(state, receiver, avatarguide != 0, sampling, projection, pixeloffset);
            }
            state.reconstructedtexture = state.result;
            if(state.temporal)
                state.reconstructedtexture = accumulatereflections(surface, state.result, projection, pixeloffset, int(sampling), rough,
                                                                   temporaldebug(state) ? state.debugmode : 0, timed, avatarguide != 0);
            state.presentedtexture = state.reconstructedtexture;
            state.compositiondebug = 0;
            if(upscale && (!state.debugmode || state.debugmode >= SPATIAL_OUTPUT))
            {
                const int weight = state.debugmode >= SPATIAL_DEPTH && state.debugmode <= SPATIAL_ROUGHNESS ?
                                   state.debugmode - SPATIAL_DEPTH : -1;
                if(GLuint upscaled = upscalereflections(state.reconstructedtexture, rough, weight, timed, avatarguide ? avatarworld : nullptr))
                {
                    state.presentedtexture = upscaled;
                    state.upscaled = true;
                }
            }
            if(state.debugmode == SPATIAL_COMPOSITION)
                state.compositiondebug = debugreflectioncomposition(state.presentedtexture, pixeloffset, avatarguide ? avatarworld : nullptr);
            if(receiverscope >= 0) end(receiverscope);
            if(allscope >= 0) end(allscope);
            if(totalscope >= 0) end(totalscope);
            if(receiver || avatarguide)
            {
                glActiveTexture_(GL_TEXTURE0 + reflectionreceiverunit);
                glBindTexture(target, 0);
                if(receiver) glBindImageTexture_(receivermetadataunit, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RG32UI);
            }
            glBindImageTexture_(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA16F);
            loopi(scratchimages) glBindImageTexture_(1 + i, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA32UI);
            if(state.hybrid && !state.screenonly) glBindImageTexture_(fallbackmaskunit, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8UI);
            for(uint binding = NODE_BINDING; binding < MATERIAL_BINDING_COUNT; ++binding)
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, binding, 0);
            glUseProgram_(GLuint(previousprogram));
            glActiveTexture_(GL_TEXTURE0);
            state.presentedbatches = state.batches;
            state.presentedkey = settings;
            state.presentedmode = state.tracemode;
            state.presentedstage = state.profilestage;
            state.presentedwide = reflectionwideblases();
            state.presentedrough = rough;
            state.presentedblue = state.usebluenoise;
            state.presented = true;
            state.batches = 0;
            return true;
        }

        unsigned int reflectiontexture(ReflectionSurface surface)
        {
            const TraceState &state = states[surface];
            return state.presented && !state.debugmode ? state.presentedtexture : 0;
        }

        unsigned int reflectionmetadata(ReflectionSurface surface)
        {
            const TraceState &state = states[surface];
            return state.presented ? state.metadata : 0;
        }

        bool reflectionreceiverupscaled(ReflectionSurface surface)
        {
            const TraceState &state = states[surface];
            return state.presented && state.upscaled;
        }

        void bindreflectionreceiverparams()
        {
            GLOBALPARAMF(rtReceiverClipPlanes, nearplane, float(farplane));
            GLOBALPARAMF(rtReceiverUpscale, pbrroughnessscale, float(rtreflectionrough));
        }

        bool reflectiondebugview()
        {
            const TraceState &state = states[REFLECTION_OPAQUE];
            if(mainmenu || !state.presented || !state.debugmode) return false;
            if(state.debugmode >= SPATIAL_DEPTH && state.debugmode <= SPATIAL_ROUGHNESS && !state.upscaled)
            {
                draw_text("Reflection weights unavailable. Enable reduced-resolution spatial upscaling.", 0, 0);
                return true;
            }
            GLuint texture = state.presentedtexture;
            if(state.debugmode == 19) texture = state.checkerboardraw[state.frameparity ^ 1];
            else if(state.debugmode == SPATIAL_INPUT) texture = state.reconstructedtexture;
            else if(state.debugmode == SPATIAL_COMPOSITION) texture = state.compositiondebug;
            if(!texture) return false;
            if(state.debugmode >= SPATIAL_INPUT)
            {
                Shader *shader = useshaderbyname("rtreflectionradiancehud");
                if(!shader || !shader->loaded()) return false;
                shader->set();
            }
            else SETSHADER(hudrgb);
            glActiveTexture_(GL_TEXTURE0);
            GLint previous = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
            glBindTexture(GL_TEXTURE_2D, texture);
            gle::colorf(1, 1, 1);
            debugquad(0, 0, hudw, hudh);
            glBindTexture(GL_TEXTURE_2D, GLuint(previous));
            hudshader->set();
            return true;
        }

        const char *reflectionprofile()
        {
            const TraceState &state = states[REFLECTION_OPAQUE];
            if(mainmenu || !state.presented) return NULL;
            static string summary;
            const char *const modes[] = { "Bindless", "Coverage + batched shading", "Batched traversal + shading" };
            string detail;
            const bool stats = rtreflectionstats || rtreflectionmaterialstats;
            if(stats && state.sampled && state.sampledkey == state.statsepoch)
            {
                const double success = state.counts[SCREEN_RAYS] ? 100.0*state.counts[SCREEN_HITS]/state.counts[SCREEN_RAYS] : 0.0;
                const double meantaps = state.counts[SCREEN_RAYS] ? double(state.counts[SCREEN_TAPS])/state.counts[SCREEN_RAYS] : 0.0;
                formatstring(detail, "Primary %u  SSR %u/%u (%.1f%%, %.1f taps)  ClosestHit %u  World hits %u  Env %u  Rejected %u",
                             state.counts[SOURCE_RAYS], state.counts[SCREEN_HITS], state.counts[SCREEN_RAYS], success, meantaps,
                             state.counts[BVH_RAYS], state.counts[BVH_HITS], state.counts[ENVIRONMENT_RAYS], state.counts[SCREEN_REJECTED]);
            }
            else formatstring(detail, "Ray statistics %s", !stats ? "off" :
                              (state.statsavailable ? "pending" : "unavailable"));
            const char *samplingmode = state.presentedkey & screenonlykey ? "SSR-only" :
                                       state.presentedkey & (1u << 3) ? "Hybrid FullRT" :
                                       state.presentedkey & (1u << 2) ? "Hybrid" : "RT-only";
            const char *const stages[] = { "", "Ray generation", "Geometry", "Alpha acceptance", "Attributes", "Material", "Complete" };
            const char *stage = rtreflectionprofilestage && !state.presentedstage ? "Profile stage unavailable" : stages[state.presentedstage];
            const char *kernel = state.presentedwide ? "TinyBVH CWBVH" : "Binary BVH";
            formatstring(summary, "%s  %s  %s  Blue Noise %s  %u batches  %s  %s  %s",
                         state.presentedkey & screenonlykey ? "Screen space" : modes[state.presentedmode], samplingmode,
                         state.presentedrough ? "Rough" : "Mirror", state.presentedblue ? "on" : "off",
                         state.presentedmode == BINDLESS_TRACE ? 0 : state.presentedbatches, stage, kernel, detail);
            return summary;
        }

        const char *reflectionresolutionprofile(ReflectionSurface surface, bool details)
        {
            const TraceState &state = states[surface];
            if(mainmenu || !state.presented) return NULL;
            static string summary;
            const bool receiver = surface != REFLECTION_OPAQUE;
            const bool native = state.width == state.viewportwidth && state.height == state.viewportheight;
            const bool fulloutput = state.upscaled && !receiver;
            const double upscalebytes = receiver ? 0.0 : double(reflectionupscalebytes());
            const char *const surfaces[] = { "Opaque", "Water", "Glass" };
            const char *upscale = state.upscaled ? (receiver ? "in material" : "active") :
                                  native ? "bypassed (native)" : "bypassed (nearest)";
            formatstring(summary, "%s  trace %dx%d  reconstructed %dx%d  output %dx%d  upscale %s  %.1f KiB upscale VRAM",
                         surfaces[surface], state.tracewidth, state.height, state.width, state.height,
                         fulloutput ? state.viewportwidth : state.width, fulloutput ? state.viewportheight : state.height, upscale,
                         upscalebytes/1024.0);
            if(details && !receiver)
            {
                const bool checkerboard = state.checkerboardraw[0] != 0;
                const unsigned long long pixels = static_cast<unsigned long long>(state.width) * state.height;
                // After reconstruction, frameparity is the parity for the next frame.
                const unsigned long long candidates = checkerboard ? (pixels + state.frameparity)/2 : pixels;
                const double tracepixels = double(state.tracewidth) * state.height;
                const int scratchbytes = (hitimages[0] ? rayimagebytes : 0) + (hitimages[2] ? 16 : 0) + (fallbackmask ? maskbytes : 0);
                const double bytes = 8.0 * pixels + (checkerboard ? 16.0 * tracepixels : 0.0) + scratchbytes * tracepixels +
                                     (state.statsbuffer ? sizeof(state.counts) : 0) + (bluenoisetexture ? 4 * noisesize * noisesize : 0) +
                                     reflectiontemporalbytes(REFLECTION_OPAQUE) + upscalebytes;
                defformatstring(total, "  %llu candidate rays  %.1f KiB total VRAM  AS flags +0 B", candidates, bytes/1024.0);
                concatstring(summary, total);
            }
            return summary;
        }

        unsigned long long transparentreflectionbytes()
        {
            unsigned long long bytes = 0;
            for(int i = REFLECTION_WATER; i < REFLECTION_SURFACES; ++i)
            {
                const TraceState &state = states[i];
                bytes += 16ull * state.width * state.height + (state.checkerboardraw[0] ? 8ull * state.tracewidth * state.height : 0) +
                         (state.statsbuffer ? sizeof(state.counts) : 0) + reflectiontemporalbytes(ReflectionSurface(i));
            }
            return bytes;
        }

        const char *reflectionworkprofile()
        {
            const TraceState &state = states[REFLECTION_OPAQUE];
            if(mainmenu || !state.presented || !rtreflectionstats || !state.sampled ||
               state.sampledkey != state.statsepoch || !state.counts[BVH_RAYS]) return NULL;
            static string summary;
            const auto perquery = [&](Counter counter) { return double(worktotal(state, counter))/state.counts[BVH_RAYS]; };
            formatstring(summary, "Per query: Static %.1f  TLAS %.1f  BLAS %.1f  Entries %.1f  Transforms %.1f  Bounds %.1f  Triangles %.1f"
                         "  Triangle tests in sample %llu  Stack %u/%u words  Overflows %llu", perquery(STATIC_NODES), perquery(TLAS_NODES),
                         perquery(BLAS_NODES), perquery(BLAS_ENTRIES), perquery(BLAS_TRANSFORMS), perquery(BOUNDS_TESTS), perquery(TRIANGLE_TESTS),
                         static_cast<unsigned long long>(worktotal(state, TRIANGLE_TESTS)),
                         state.counts[STACK_PEAK], stackcapacity,
                         static_cast<unsigned long long>(worktotal(state, STACK_OVERFLOWS)));
            return summary;
        }

        const char *reflectionmaterialprofile()
        {
            const TraceState &state = states[REFLECTION_OPAQUE];
            if(mainmenu || !state.presented || !rtreflectionmaterialstats || !state.sampled || state.sampledkey != state.statsepoch) return NULL;
            static string summary;
            const auto total = [&](Counter counter) { return static_cast<unsigned long long>(worktotal(state, counter)); };
            formatstring(summary, "Material per sample: Metadata %llu  Opaque %llu  Cutout %llu  Coverage samples %llu  Rejected %llu"
                         "  Reconstructions %llu", total(METADATA_ACCESSES), total(OPAQUE_CANDIDATES), total(CUTOUT_CANDIDATES),
                         total(COVERAGE_SAMPLES), total(REJECTED_CUTOUTS), total(MATERIAL_RECONSTRUCTIONS));
            return summary;
        }

        ICOMMAND(rtreflectionwork, "", (),
        {
            const char *work = reflectionworkprofile();
            const char *material = reflectionmaterialprofile();
            if(work) conoutf("%s", work);
            if(material) conoutf("%s", material);
            if(!work && !material) conoutf("No reflection traversal statistics sample available");
        });

        void resetreflections()
        {
            for(TraceState &state : states)
            {
                releasetextures(state);
                releasestats(state);
                state = {};
            }
            releasescratch();
            releasereflectionmaterials();
            resetreflectiontemporal();
            resetreflectionupscale();
            resetreflectioncompositiondebug();
        }

        unsigned int candelabluenoisetexture()
        {
            return preparebluenoise() ? bluenoisetexture : 0;
        }

        void cleanupcandelabluenoise()
        {
            releasebluenoise();
        }

        void cleanupreflections()
        {
            resetreflections();
            cleanupreflectiontemporal();
            cleanupreflectionspatial();
            for(auto &receiver : traceprograms.regular) for(auto &kind : receiver)
            for(auto &multisampled : kind) for(auto &rectangle : multisampled)
            for(auto &debug : rectangle) for(auto &noise : debug) for(Program &program : noise)
            {
                cancelcomputeprogram(program.ticket);
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
            for(auto &receiver : checkerboardprograms) for(auto &multisampled : receiver) for(Program &program : multisampled)
            {
                cancelcomputeprogram(program.ticket);
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
            for(auto &mode : traceprograms.profile) for(auto &stage : mode)
            for(auto &multisampled : stage) for(auto &rectangle : multisampled)
            for(auto &noise : rectangle) for(Program &program : noise)
            {
                cancelcomputeprogram(program.ticket);
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
            checked = false;
        }
    }
}
