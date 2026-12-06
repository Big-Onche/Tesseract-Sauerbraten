#include "../../engine/engine.h"
#include "internal.h"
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
                HYBRID, FULL_RT, ROUGH_SPEC, VIEW_PROJECTION, VIEWPORT, NEAR_PLANE, TRACE_TIME, PACKED_NORMAL,
                DEBUG, MOTION_VALID, PREVIOUS_SCREEN, DEBUG_WORLD, DEBUG_LIGHT_SCALE, DEBUG_HDR_GAMMA,
                REFLECTION_SIZE, CHECKERBOARD, FRAME_PARITY, CURRENT_PROJECTION, PREVIOUS_PROJECTION, MATERIAL_RANGE, MATERIAL_TIME, LEGACY_SCALE,
                UNIFORM_COUNT
            };
            enum TraceProgram
            {
                BINDLESS_TRACE, COVERAGE_TRACE, BATCHED_TRACE, BATCH_SHADE,
                SSR_CLASSIFY, BINDLESS_FALLBACK, COVERAGE_FALLBACK, FALLBACK_SHADE, TRACE_PROGRAMS
            };
            constexpr GLuint fallbackmaskunit = 4;
            constexpr int rayimagebytes = 32, maskbytes = 1;
            enum Counter
            {
                SOURCE_RAYS, SCREEN_RAYS, SCREEN_HITS, BVH_RAYS, ENVIRONMENT_RAYS, BVH_HITS, SCREEN_TAPS, SCREEN_REJECTED,
                TLAS_NODES, BLAS_NODES, BLAS_ENTRIES, BLAS_TRANSFORMS, BOUNDS_TESTS, TRIANGLE_TESTS, ACCEPTANCE_TESTS, CUTOUT_TESTS, REJECTED_HITS,
                STACK_OVERFLOWS, STATIC_NODES, COUNTER_COUNT, WORK_COUNTER_COUNT = COUNTER_COUNT - TLAS_NODES,
                STACK_PEAK = COUNTER_COUNT + WORK_COUNTER_COUNT
            };
            constexpr uint stackcapacity[] = { 16, 24, 40, 64 };
            constexpr int skyunit = MATERIAL_TEXTURE_UNITS + 3, shadowunit = skyunit + 1, noiseunit = shadowunit + 1;
            constexpr int noisesize = 1024;
            const char *const noisepath = "candela/Source/Res/bluenoise_hr.png";
            const char *const uniformnames[UNIFORM_COUNT] =
            {
                "rtSceneBase", "rtWorldMatrix", "rtCamera", "rtFarPlane", "rtPixelOffset", "rtDepthFormat", "rtFirstBatch", "rtLastBatch",
                "rtLit", "rtSunColor", "rtAmbient", "rtCascadeMask", "csmmatrix", "csmtc", "csmoffset", "csmz",
                "shadowatlasscale", "rtHybrid", "rtFullRT", "rtRoughSpec", "rtViewProjection", "rtViewport", "rtNearPlane",
                "rtTraceTime", "rtPackedNormal", "rtDebug", "rtMotionValid", "rtPreviousScreen", "rtDebugWorld", "rtDebugLightScale",
                "rtDebugHDRGamma", "rtReflectionSize", "rtCheckerboard", "rtFrameParity", "rtCurrentProjection", "rtPreviousProjection",
                "rtMaterialRange", "rtTime", "rtLegacyScale"
            };
            struct Program
            {
                GLuint name;
                GLint uniforms[UNIFORM_COUNT];
                bool attempted;
            };
            struct TracePrograms
            {
                Program regular[TRACE_PROGRAMS][2][2][2][2][2];
                Program profile[5][2][2][2][2];
            };
            TracePrograms traceprograms[sizeof(stackcapacity)/sizeof(stackcapacity[0])][2];
            Program checkerboardprograms[2][2];
            GLuint result, presentedtexture, checkerboardraw[2], hitimages[3], fallbackmask, statsbuffer, bluenoisetexture;
            int width, height, tracewidth, viewportwidth, viewportheight, frameparity, nextsample, debugmode;
            uint batches, presentedbatches, pendingkey, sampledkey, presentedkey, historykey, statsepoch, statsframe;
            uint64_t statsmode;
            uint traversalvariant, presentedvariant;
            uint preparedmaterials;
            TraceProgram tracemode, presentedmode;
            int profilestage, presentedstage;
            bool hybrid, hybridsplit;
            bool presentedwide;
            bool bindlesssupported, statsavailable, presentedrough, presentedblue;
            bool checked, available, presented, sampled, debugworld;
            bool bluenoisesupported, bluenoiseattempted, usebluenoise, historyvalid, temporal;
            int historysamples, historydepthformat;
            matrix4 previousprojection;
            uint counts[STACK_PEAK + 1];
            uint *mappedstats;
            GLsync statsfence;
            typedef void (APIENTRYP BufferStorage)(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags);
            BufferStorage bufferstorage;
            PFNGLFENCESYNCPROC fencesync;
            PFNGLCLIENTWAITSYNCPROC pollsync;
            PFNGLDELETESYNCPROC deletesync;

            bool tracedebug()
            {
                return debugmode > 0 && debugmode <= 16;
            }

            uint selecttraversalvariant()
            {
                const uint required = traversalstackwords(), largest = sizeof(stackcapacity)/sizeof(stackcapacity[0]) - 1;
                uint index = 0;
                while(index < largest && stackcapacity[index] < required) ++index;
                return index;
            }

            bool checkerboarddebug()
            {
                return debugmode == 17 || debugmode == 18 || debugmode == 20 || debugmode == 21;
            }

            bool temporaldebug()
            {
                return debugmode >= 23;
            }

            void releasestats()
            {
                if(statsfence) deletesync(statsfence);
                if(statsbuffer) glDeleteBuffers_(1, &statsbuffer);
                statsfence = NULL;
                statsbuffer = 0;
                mappedstats = NULL;
            }

            void releasecheckerboard()
            {
                if(checkerboardraw[0] || checkerboardraw[1]) glDeleteTextures(2, checkerboardraw);
                checkerboardraw[0] = checkerboardraw[1] = 0;
                frameparity = 0;
                historyvalid = false;
            }

            void releasefallbackmask()
            {
                if(fallbackmask) glDeleteTextures(1, &fallbackmask);
                fallbackmask = 0;
            }

            void releasetextures()
            {
                if(result) glDeleteTextures(1, &result);
                if(hitimages[0] || hitimages[1] || hitimages[2]) glDeleteTextures(3, hitimages);
                memset(hitimages, 0, sizeof(hitimages));
                releasefallbackmask();
                releasecheckerboard();
                result = 0;
                width = height = tracewidth = viewportwidth = viewportheight = 0;
                presented = false;
            }

            Program &traceprogram(TraceProgram kind, bool multisampled, bool rectangle, bool debug, bool bluenoise, bool stats,
                                  int stage)
            {
                const bool primary = kind <= BATCHED_TRACE;
                const bool stackless = kind == SSR_CLASSIFY || kind == BATCH_SHADE || kind == FALLBACK_SHADE;
                TracePrograms &programs = traceprograms[stackless ? 0 : traversalvariant][primary && !hybrid];
                if(stage > 0 && stage < 6) return programs.profile[stage - 1][multisampled][rectangle][bluenoise][stats];
                return programs.regular[kind][multisampled][rectangle][debug][bluenoise][stats];
            }

            bool load(TraceProgram kind, bool multisampled, bool rectangle, bool debug, bool bluenoise,
                      bool stats = false, int stage = 0)
            {
                Program &program = traceprogram(kind, multisampled, rectangle, debug, bluenoise, stats, stage);
                if(program.attempted) return program.name != 0;
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/reflections.cfg")) return false;
                const char *source = getalias("rtreflectionsource");
                if(!source || !*source) return false;
                string profiledefine = "";
                if(stage > 0 && stage < 6) formatstring(profiledefine, "#define RT_REFLECTION_PROFILE_STAGE %d\n", stage);
                string traversaldefine = "";
                if(kind != SSR_CLASSIFY && kind != BATCH_SHADE && kind != FALLBACK_SHADE)
                    formatstring(traversaldefine, "#define RT_TRAVERSAL_STACK_WORDS %u\n", stackcapacity[traversalvariant]);
                const bool bindless = kind == BINDLESS_TRACE || kind == BINDLESS_FALLBACK;
                const bool shade = kind == BATCH_SHADE || kind == FALLBACK_SHADE;
                const char *sources[] =
                {
                    "#version 430\n",
                    bindless ? "#extension GL_ARB_bindless_texture : require\n#extension GL_NV_gpu_shader5 : require\n"
                               "#define RT_REFLECTION_BINDLESS\n" : kind == SSR_CLASSIFY ? "" : "#define RT_REFLECTION_SPLIT\n",
                    kind == COVERAGE_TRACE || kind == COVERAGE_FALLBACK ? "#define RT_REFLECTION_COVERAGE\n" : "",
                    kind == BATCHED_TRACE ? "#define RT_REFLECTION_BATCHED\n" : "",
                    shade ? "#define RT_REFLECTION_SHADE\n" : "",
                    kind == SSR_CLASSIFY ? "#define RT_REFLECTION_CLASSIFY\n" : "",
                    kind == BINDLESS_FALLBACK || kind == COVERAGE_FALLBACK ? "#define RT_REFLECTION_FALLBACK\n" : "",
                    kind == FALLBACK_SHADE ? "#define RT_REFLECTION_MASKED_SHADE\n" : "",
                    kind <= BATCHED_TRACE && !hybrid ? "#define RT_REFLECTION_NO_SSR\n" : "",
                    multisampled ? "#define RT_REFLECTION_MSAA\n" : "",
                    rectangle ? "#define RT_REFLECTION_RECT_SHADOW\n" : "", debug ? "#define RT_REFLECTION_DEBUG\n" : "",
                    bluenoise ? "#define RT_REFLECTION_BLUE_NOISE\n" : "", stats ? "#define RT_REFLECTION_STATS\n" : "",
                    profiledefine, traversaldefine, source
                };
                const char *const names[] =
                {
                    "Bindless reflection trace and shade", "Reflection coverage trace", "Batched reflection trace", "Reflection hit shading",
                    "Reflection SSR classification", "Bindless reflection RT fallback", "Reflection coverage RT fallback",
                    "Reflection fallback hit shading"
                };
                program.name = compilecomputeprogram(names[kind], sources, sizeof(sources)/sizeof(sources[0]));
                if(!program.name) return false;
                loopi(UNIFORM_COUNT) program.uniforms[i] = glGetUniformLocation_(program.name, uniformnames[i]);
                return true;
            }

            bool loadcheckerboard(bool multisampled, bool debug)
            {
                Program &program = checkerboardprograms[multisampled][debug];
                if(program.attempted) return program.name != 0;
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/checkerboard.cfg")) return false;
                const char *source = getalias("rtcheckerboardsource");
                if(!source || !*source) return false;
                const char *sources[] =
                {
                    "#version 430\n", multisampled ? "#define RT_REFLECTION_MSAA\n" : "",
                    debug ? "#define RT_CHECKERBOARD_DEBUG\n" : "", source
                };
                program.name = compilecomputeprogram(debug ? "Reflection checkerboard diagnostics" : "Reflection checkerboard reconstruction",
                                                     sources, sizeof(sources)/sizeof(sources[0]));
                if(!program.name) return false;
                loopi(UNIFORM_COUNT) program.uniforms[i] = glGetUniformLocation_(program.name, uniformnames[i]);
                return true;
            }

            void releasebluenoise()
            {
                if(bluenoisetexture) glDeleteTextures(1, &bluenoisetexture);
                bluenoisetexture = 0;
                bluenoiseattempted = usebluenoise = false;
            }

            bool preparebluenoise()
            {
                if(bluenoiseattempted) return bluenoisetexture != 0;
                bluenoiseattempted = true;
                if(!bluenoisesupported)
                {
                    conoutf(CON_WARN, "Reflection Blue Noise needs one more compute texture unit. Using hash sampling.");
                    return false;
                }
                ImageData image;
                if(!loadimage(noisepath, image) || image.w != noisesize || image.h != noisesize || image.bpp != 4 ||
                   image.pitch != noisesize*4)
                {
                    conoutf(CON_WARN, "Could not load Candela's reflection Blue Noise (%s). Using hash sampling.", noisepath);
                    return false;
                }

                glGenTextures(1, &bluenoisetexture);
                if(!bluenoisetexture)
                {
                    conoutf(CON_WARN, "Could not allocate Candela's reflection Blue Noise. Using hash sampling.");
                    return false;
                }
                glActiveTexture_(GL_TEXTURE0 + noiseunit);
                glBindTexture(GL_TEXTURE_2D, bluenoisetexture);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                // Candela reads only the red channel, with no row flip, mipmaps, or sRGB conversion.
                glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, noisesize, noisesize, 0, GL_RGBA, GL_UNSIGNED_BYTE, image.data);
                GLint uploadedwidth = 0;
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &uploadedwidth);
                glBindTexture(GL_TEXTURE_2D, 0);
                glActiveTexture_(GL_TEXTURE0);
                if(uploadedwidth == noisesize) return true;
                releasebluenoise();
                bluenoiseattempted = true;
                conoutf(CON_WARN, "Could not upload Candela's reflection Blue Noise. Using hash sampling.");
                return false;
            }

            void allocatetexture(GLuint &texture, GLenum format, int w, int h)
            {
                if(!texture) glGenTextures(1, &texture);
                if(!texture) return;
                glBindTexture(GL_TEXTURE_2D, texture);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                const GLenum external = format == GL_R8UI ? GL_RED_INTEGER : format == GL_RGBA32UI ? GL_RGBA_INTEGER : GL_RGBA;
                const GLenum type = format == GL_R8UI ? GL_UNSIGNED_BYTE : format == GL_RGBA32UI ? GL_UNSIGNED_INT : GL_FLOAT;
                glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, external, type, NULL);
            }

            bool preparetextures(int w, int h, bool scratch, bool checkerboard)
            {
                const int packedwidth = checkerboard ? (w + 1)/2 : w;
                // Coverage shares the first two hit images with the classifier's full-precision ray.
                const int scratchimages = scratch ? 3 : hybridsplit ? 2 : 0;
                if(result && viewportwidth == vieww && viewportheight == viewh && (hitimages[0] != 0) == (scratchimages != 0) &&
                   (hitimages[2] != 0) == scratch && (fallbackmask != 0) == hybridsplit && width == w && height == h &&
                   tracewidth == packedwidth && (checkerboardraw[0] != 0) == checkerboard) return true;
                sampled = false;
                if(statsfence) releasestats();
                if(!checkerboard) releasecheckerboard();
                if(viewportwidth != vieww || viewportheight != viewh || width != w || height != h) invalidatereflectionhistory();
                if(!hybridsplit) releasefallbackmask();
                for(int i = scratchimages; i < 3; ++i) if(hitimages[i])
                {
                    glDeleteTextures(1, &hitimages[i]);
                    hitimages[i] = 0;
                }
                glActiveTexture_(GL_TEXTURE0 + skyunit);
                for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
                {
                    if(glerr) glerror(__FILE__, __LINE__, error);
                }
                if(!result || width != w || height != h) allocatetexture(result, GL_RGBA16F, w, h);
                const bool tracesizediffers = tracewidth != packedwidth || height != h;
                loopi(scratchimages) if(!hitimages[i] || tracesizediffers)
                    allocatetexture(hitimages[i], GL_RGBA32UI, packedwidth, h);
                if(hybridsplit && (!fallbackmask || tracesizediffers)) allocatetexture(fallbackmask, GL_R8UI, packedwidth, h);
                if(checkerboard && (!checkerboardraw[0] || tracesizediffers))
                    for(GLuint &raw : checkerboardraw) allocatetexture(raw, GL_RGBA16F, packedwidth, h);
                glBindTexture(GL_TEXTURE_2D, 0);
                glActiveTexture_(GL_TEXTURE0);
                const GLenum error = glGetError();
                if(error != GL_NO_ERROR || !result || (scratchimages && (!hitimages[0] || !hitimages[1])) ||
                   (scratch && !hitimages[2]) || (hybridsplit && !fallbackmask) || (checkerboard && (!checkerboardraw[0] || !checkerboardraw[1])))
                {
                    releasetextures();
                    return false;
                }
                width = w;
                height = h;
                tracewidth = packedwidth;
                viewportwidth = vieww;
                viewportheight = viewh;
                return true;
            }

            void reconstructcheckerboard(uint sampling, const matrix4 &projection, const vec2 &pixeloffset)
            {
                const Program &program = checkerboardprograms[msaasamples != 0][checkerboarddebug()];
                const GLint *locations = program.uniforms;
                const bool reuse = historyvalid && historykey == sampling && historysamples == msaasamples && historydepthformat == gdepthformat;
                glUseProgram_(program.name);
                glUniformMatrix4fv_(locations[MATRIX], 1, GL_FALSE, worldmatrix.a.v);
                glUniformMatrix4fv_(locations[CURRENT_PROJECTION], 1, GL_FALSE, projection.a.v);
                if(reuse) glUniformMatrix4fv_(locations[PREVIOUS_PROJECTION], 1, GL_FALSE, previousprojection.a.v);
                glUniform3fv_(locations[CAMERA], 1, camera1->o.v);
                glUniform1f_(locations[NEAR_PLANE], nearplane);
                glUniform1f_(locations[FAR_PLANE], float(farplane));
                glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
                glUniform2i_(locations[VIEWPORT], viewportwidth, viewportheight);
                glUniform1i_(locations[DEPTH_FORMAT], gdepthformat);
                glUniform1i_(locations[FRAME_PARITY], frameparity);
                glUniform1i_(locations[MOTION_VALID], reuse);
                glUniform1i_(locations[DEBUG], debugmode);
                glActiveTexture_(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, checkerboardraw[frameparity]);
                glActiveTexture_(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, reuse ? checkerboardraw[frameparity ^ 1] : 0);
                glBindImageTexture_(0, result, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
                glDispatchCompute_((width + 15)/16, (height + 15)/16, 1);
                glMemoryBarrier_(GL_TEXTURE_FETCH_BARRIER_BIT);
                glBindTexture(GL_TEXTURE_2D, 0);
                glActiveTexture_(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, 0);
                previousprojection = projection;
                historykey = sampling;
                historysamples = msaasamples;
                historydepthformat = gdepthformat;
                historyvalid = true;
                frameparity ^= 1;
            }

            uint64_t worktotal(Counter counter)
            {
                return counts[counter] + (uint64_t(counts[counter + WORK_COUNTER_COUNT]) << 32);
            }

            bool samplestats(bool enabled)
            {
                if(statsfence)
                {
                    GLenum status = pollsync(statsfence, 0, 0);
                    if(status == GL_TIMEOUT_EXPIRED) return false;
                    deletesync(statsfence);
                    statsfence = NULL;
                    if(status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED)
                    {
                        memcpy(counts, mappedstats, sizeof(counts));
                        sampled = true;
                        sampledkey = pendingkey;
                        if(sampledkey == statsepoch)
                        {
                            using namespace profiling;
                            if(hybrid)
                            {
                                const double rays = counts[SCREEN_RAYS];
                                record(statsframe, RT_SSR_RAYS, rays);
                                record(statsframe, RT_SSR_HITS, counts[SCREEN_HITS]);
                                if(rays)
                                {
                                    record(statsframe, RT_SSR_SUCCESS, 100.0*counts[SCREEN_HITS]/rays);
                                    record(statsframe, RT_SSR_TAPS, counts[SCREEN_TAPS]/rays);
                                }
                                if(tracemode != BATCHED_TRACE) record(statsframe, RT_FALLBACK_RAYS, counts[BVH_RAYS]);
                            }
                            if(counts[BVH_RAYS])
                            {
                                const double rays = counts[BVH_RAYS];
                                record(statsframe, RT_STATIC_NODES, worktotal(STATIC_NODES)/rays);
                                record(statsframe, RT_INSTANCE_NODES, (worktotal(TLAS_NODES) + worktotal(BLAS_NODES))/rays);
                                record(statsframe, RT_AABB_TESTS, worktotal(BOUNDS_TESTS)/rays);
                                record(statsframe, RT_TRIANGLE_TESTS, worktotal(TRIANGLE_TESTS)/rays);
                                record(statsframe, RT_BLAS_ENTRIES, worktotal(BLAS_ENTRIES)/rays);
                            }
                        }
                    }
                    else releasestats();
                }
                if(!enabled ||
                   (statsepoch == pendingkey && totalmillis < nextsample) ||
                   !bufferstorage || !glMapBufferRange_ ||
                   !fencesync || !pollsync || !deletesync) return false;
                nextsample = totalmillis + 200;
                if(!statsbuffer)
                {
                    glGenBuffers_(1, &statsbuffer);
                    if(!statsbuffer) return false;
                    const GLbitfield flags = GL_MAP_READ_BIT | GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, statsbuffer);
                    bufferstorage(GL_SHADER_STORAGE_BUFFER, sizeof(counts), NULL, flags);
                    mappedstats = static_cast<uint *>(glMapBufferRange_(GL_SHADER_STORAGE_BUFFER, 0, sizeof(counts), flags));
                    if(!mappedstats)
                    {
                        releasestats();
                        return false;
                    }
                }
                memset(mappedstats, 0, sizeof(counts));
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING_COUNT, statsbuffer);
                pendingkey = statsepoch;
                statsframe = profiling::recordingframe;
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
        VARP(rtreflectionunlit, 0, 0, 1);
        VARP(rtreflectionhybrid, 0, 1, 1);
        VARP(rtreflectionhybridsplit, 0, 0, 1);
        VARP(rtreflectionfullrt, 0, 0, 1);
        VARP(rtreflectionrough, 0, 1, 1);
        FVARFP(rtreflectionresolution, 0.25f, 0.5f, 1.0f,
        {
            releasetextures();
            resetreflectiontemporal();
            if(statsfence) releasestats();
            batches = 0;
            sampled = false;
        });
        VAR(rtreflectionprofilestage, 0, 0, 6);
        VAR(rtreflectionprofilefixedseed, 0, 0, 1);
        VARFP(rtreflectionstats, 0, 0, 1,
        {
            if(!rtreflectionstats)
            {
                releasestats();
                sampled = false;
                nextsample = 0;
            }
        });
        VARFP(rtreflectioncheckerboard, 0, 1, 1,
        {
            invalidatereflectionhistory();
            if(!rtreflectioncheckerboard)
            {
                releasecheckerboard();
                presented = sampled = false;
                if(statsfence) releasestats();
            }
        });
        VARFP(rtreflectionbluenoise, 0, 0, 1,
        {
            if(!rtreflectionbluenoise) releasebluenoise();
        });
        VAR(rtreflectiondebug, 0, 0, 30);
        VAR(rtreflectiondebugbvh, 0, 0, 1);

        bool reflectionsupported()
        {
            if(!rtreflections || !supported() || !hasCompute || !glGenSamplers_ || !glBindSampler_ ||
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

        bool preparereflections()
        {
            presented = false;
            batches = 0;
            if(!reflectionsupported() || pbrspecularscale <= 0.0f || vieww <= 0 || viewh <= 0)
            {
                invalidatereflectionhistory();
                return false;
            }
            const bool multisampled = msaasamples != 0, rectangle = shadowatlastarget == GL_TEXTURE_RECTANGLE;
            traversalvariant = selecttraversalvariant();
            debugmode = rtreflectiondebug;
            const bool debug = tracedebug();
            debugworld = debug && rtreflectiondebugbvh;
            if(!preparereflectionmaterials())
            {
                invalidatereflectionhistory();
                return false;
            }
            hybrid = rtreflectionhybrid != 0;
            bool requestsplit = hybrid && rtreflectionhybridsplit && !debug &&
                                (!rtreflectionprofilestage || rtreflectionprofilestage == 6);
            const bool requestblue = rtreflectionbluenoise && preparebluenoise();
            auto loadtrace = [&](TraceProgram kind)
            {
                const TraceProgram fallback = kind == BINDLESS_TRACE ? BINDLESS_FALLBACK : COVERAGE_FALLBACK;
                const bool splitavailable = requestsplit && kind != BATCHED_TRACE &&
                                            load(fallback, false, rectangle, false, false) &&
                                            (kind == BINDLESS_TRACE || load(FALLBACK_SHADE, false, rectangle, false, false));
                hybridsplit = splitavailable && requestblue && load(SSR_CLASSIFY, multisampled, rectangle, false, true);
                usebluenoise = requestblue && (hybridsplit || load(kind, multisampled, rectangle, debug, true));
                if(usebluenoise) return true;
                hybridsplit = splitavailable && load(SSR_CLASSIFY, multisampled, rectangle, false, false);
                return hybridsplit || load(kind, multisampled, rectangle, debug, false);
            };

            uint count = 1;
            tracemode = BINDLESS_TRACE;
            if(!bindlesssupported || !loadtrace(tracemode) || !preparebindlessmaterials())
            {
                count = preparereflectionbatches();
                tracemode = COVERAGE_TRACE;
                if(!loadtrace(tracemode) || !preparecoveragematerials()) tracemode = BATCHED_TRACE;
                if(!count || (tracemode == BATCHED_TRACE && !loadtrace(tracemode)) ||
                   (!hybridsplit && !load(BATCH_SHADE, multisampled, rectangle, debug, false)))
                {
                    invalidatereflectionhistory();
                    return false;
                }
            }

            const int w = max(1, int(ceilf(vieww * rtreflectionresolution))), h = max(1, int(ceilf(viewh * rtreflectionresolution)));
            // A single texel has no fresh neighbor to reconstruct from on the alternate parity.
            const bool checkerboard = rtreflectioncheckerboard && !debug && (w > 1 || h > 1) &&
                                      loadcheckerboard(multisampled, checkerboarddebug());
            const bool split = tracemode != BINDLESS_TRACE;
            bool prepared = preparetextures(w, h, split, checkerboard);
            if(!prepared && hybridsplit)
            {
                // Retry the existing trace at the requested resolution before dropping checkerboard.
                requestsplit = false;
                if(!loadtrace(tracemode) || (split && !load(BATCH_SHADE, multisampled, rectangle, debug, false)))
                {
                    invalidatereflectionhistory();
                    return false;
                }
                prepared = preparetextures(w, h, split, checkerboard);
            }
            if(!prepared && (!checkerboard || !preparetextures(w, h, split, false)))
            {
                invalidatereflectionhistory();
                return false;
            }
            if(!checkerboardraw[0] && !debug && !temporaldebug()) debugmode = 0;
            profilestage = hybridsplit && rtreflectionprofilestage == 6 ? 6 : 0;
            if(!hybridsplit && !debugmode && !split && rtreflectionprofilestage &&
               load(tracemode, multisampled, rectangle, false, usebluenoise, false, rtreflectionprofilestage))
                profilestage = rtreflectionprofilestage;
            temporal = (!debugmode || temporaldebug()) && preparereflectiontemporal(width, height, temporaldebug());
            if(!temporal)
            {
                invalidatereflectiontemporal();
                if(temporaldebug())
                {
                    debugmode = 0;
                    temporal = preparereflectiontemporal(width, height, false);
                }
            }
            batches = count;
            preparedmaterials = materialgeneration();
            return true;
        }

        bool reflectionspending()
        {
            return batches != 0;
        }

        void invalidatereflectionhistory()
        {
            historyvalid = false;
            invalidatereflectiontemporal();
        }

        bool tracereflections()
        {
            if(!batches) return false;
            // Particle updates can publish a scene between G-buffer preparation and reflection tracing.
            if((preparedmaterials != materialgeneration() || !ready() || traversalvariant != selecttraversalvariant()) &&
               !preparereflections()) return false;
            const bool multisampled = msaasamples != 0, rectangle = shadowatlastarget == GL_TEXTURE_RECTANGLE;
            const bool split = tracemode != BINDLESS_TRACE;
            const GLuint inputs[] = { msaasamples ? msdepthtex : gdepthtex, msaasamples ? msnormaltex : gnormaltex,
                                       msaasamples ? mscolortex : gcolortex };
            const GLenum target = msaasamples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            const bool checkerboard = checkerboardraw[0] != 0;
            const vec2 pixeloffset = msaasamples && !msaapositions.empty() ? msaapositions[0] : vec2(0.5f, 0.5f);
            GLint previousprogram = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &previousprogram);

            const bool lit = !rtreflectionunlit || debugmode == 7 || debugmode == 8 || debugmode == 11 || debugmode == 13 || debugmode == 14;
            const bool fullrt = hybrid && rtreflectionfullrt != 0;
            const bool rough = rtreflectionrough != 0;
            const uint sampling = uint(tracemode) | (uint(hybrid) << 2) | (uint(fullrt) << 3) | (uint(rough) << 4) |
                                  (uint(usebluenoise) << 5) | (uint(lit) << 6) | (uint(checkerboard) << 7) |
                                  (uint(profilestage) << 27) | (uint(rtreflectionprofilefixedseed) << 30);
            const uint settings = sampling | (uint(temporal) << 8) | (uint(msaasamples) << 9) | (uint(gdepthformat) << 17);
            using namespace profiling;
            const bool hasstatic = staticgeometrybytes() != 0, hasinstances = instancetraversalactive();
            const uint64_t profilesettings = settings | (uint64_t(reflectionwideblases()) << 31) |
                                              (uint64_t(traversalvariant) << 32) | (uint64_t(hasstatic) << 35) |
                                              (uint64_t(hasinstances) << 36) | (uint64_t(hybridsplit) << 37);
            reflectionsettings(profilesettings, viewportwidth, viewportheight, width, height);
            const uint64_t countersmode = profilesettings | (uint(debugmode) << 21) | (uint(debugworld) << 26);
            if(statsmode != countersmode)
            {
                statsmode = countersmode;
                ++statsepoch;
            }
            const TraceProgram fallback = split ? COVERAGE_FALLBACK : BINDLESS_FALLBACK;
            const TraceProgram primary = hybridsplit ? SSR_CLASSIFY : tracemode;
            statsavailable = rtreflectionstats && bufferstorage && glMapBufferRange_ && fencesync && pollsync &&
                             deletesync && load(primary, multisampled, rectangle, tracedebug(), usebluenoise, true, profilestage) &&
                             (!hybridsplit || load(fallback, false, rectangle, false, false, true));
            const bool collect = samplestats(statsavailable);
            const Program &program = traceprogram(primary, multisampled, rectangle, tracedebug(), usebluenoise, collect, profilestage);
            static const Pass totalpasses[2][2] =
            {
                { RT_REFLECTION_TOTAL, RT_REFLECTION_TOTAL_CHECKERBOARD },
                { RT_REFLECTION_TOTAL_TEMPORAL, RT_REFLECTION_TOTAL_CHECKERBOARD_TEMPORAL }
            };
            const Pass totalpass = totalpasses[temporal][checkerboard];
            Pass tracepass = hybridsplit ? RT_REFLECTION_HYBRID_TRACE : split ? RT_REFLECTION_TRACE : RT_REFLECTION_TRACE_SHADE;
            if(profilestage == 2)
            {
                tracepass = RT_REFLECTION_GEOMETRY;
                if(!hasinstances) tracepass = RT_REFLECTION_GEOMETRY_STATIC;
                else if(!hasstatic) tracepass = RT_REFLECTION_GEOMETRY_DYNAMIC;
            }
            if(collect && !debugmode)
            {
                track(totalpass);
                track(tracepass);
                if(hybridsplit)
                {
                    track(RT_REFLECTION_SSR);
                    track(RT_REFLECTION_FALLBACK);
                }
                if(split) track(RT_REFLECTION_SHADE);
                if(checkerboard) track(RT_REFLECTION_RECONSTRUCT);
                if(temporal) track(RT_REFLECTION_TEMPORAL);
            }
            if(hybridsplit)
            {
                const double tracepixels = double(tracewidth) * height;
                record(track(RT_FALLBACK_MASK_VRAM), RT_FALLBACK_MASK_VRAM, tracepixels*maskbytes/1024.0);
                record(track(RT_FALLBACK_RAY_VRAM), RT_FALLBACK_RAY_VRAM, tracepixels*rayimagebytes/1024.0);
            }
            const bool timed = !debugmode && !collect;
            const int totalscope = timed && recordingframe ? begin(totalpass) : -1;
            loopi(3)
            {
                glActiveTexture_(GL_TEXTURE0 + MATERIAL_TEXTURE_UNITS + i);
                glBindTexture(target, inputs[i]);
            }
            glActiveTexture_(GL_TEXTURE0 + skyunit);
            glBindTexture(GL_TEXTURE_CUBE_MAP, lookupenvmap(EMID_SKY));
            if(usebluenoise)
            {
                glActiveTexture_(GL_TEXTURE0 + noiseunit);
                glBindSampler_(noiseunit, 0);
                glBindTexture(GL_TEXTURE_2D, bluenoisetexture);
            }

            int cascades = 0;
            const uint cascademask = lit || rough ? bindreflectionlighting(shadowunit, cascades, lit) : 0;
            const float *ambient = lit || rough ? getglobalparam("lightscale")->fval : NULL;
            const float scale = ambient ? 1.0f/ambient[3] : 1.0f;
            auto bindprogram = [&](const Program &active)
            {
                const GLint *locations = active.uniforms;
                glUseProgram_(active.name);
                if(locations[MATERIAL_TIME] >= 0 || locations[LEGACY_SCALE] >= 0)
                    bindmaterialstate(locations[MATERIAL_TIME], locations[LEGACY_SCALE]);
                glUniform1i_(locations[LIT], lit);
                glUniform1i_(locations[PACKED_NORMAL], usepacknorm());
                if(locations[REFLECTION_SIZE] >= 0)
                {
                    glUniform2i_(locations[REFLECTION_SIZE], width, height);
                    glUniform1i_(locations[CHECKERBOARD], checkerboard);
                    glUniform1i_(locations[FRAME_PARITY], frameparity);
                }
                if(locations[VIEWPORT] >= 0) glUniform2i_(locations[VIEWPORT], viewportwidth, viewportheight);
                if(locations[MATRIX] >= 0) glUniformMatrix4fv_(locations[MATRIX], 1, GL_FALSE, worldmatrix.a.v);
                if(locations[CAMERA] >= 0) glUniform3fv_(locations[CAMERA], 1, camera1->o.v);
                if(locations[FAR_PLANE] >= 0) glUniform1f_(locations[FAR_PLANE], float(farplane));
                if(locations[PIXEL_OFFSET] >= 0) glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
                if(locations[DEPTH_FORMAT] >= 0) glUniform1i_(locations[DEPTH_FORMAT], gdepthformat);
                if(locations[VIEW_PROJECTION] >= 0) glUniformMatrix4fv_(locations[VIEW_PROJECTION], 1, GL_FALSE, camprojmatrix.a.v);
                if(locations[NEAR_PLANE] >= 0) glUniform1f_(locations[NEAR_PLANE], nearplane);
                if(locations[HYBRID] >= 0) glUniform1i_(locations[HYBRID], hybrid);
                if(locations[FULL_RT] >= 0) glUniform1i_(locations[FULL_RT], fullrt);
                if(locations[ROUGH_SPEC] >= 0) glUniform1i_(locations[ROUGH_SPEC], rough);
                if(locations[TRACE_TIME] >= 0)
                    glUniform1f_(locations[TRACE_TIME], rtreflectionprofilefixedseed ? 1.0f : float(totalmillis)*0.001f);
                if(tracedebug())
                {
                    glUniform1i_(locations[DEBUG], debugmode);
                    glUniform1i_(locations[DEBUG_WORLD], debugworld);
                    if(debugmode == 16) glUniform1f_(locations[DEBUG_HDR_GAMMA], hdrgamma);
                    const bool motionvalid = debugmode == 5 && tqaa && tqaaframe > 0;
                    glUniform1i_(locations[MOTION_VALID], motionvalid);
                    if(motionvalid) glUniformMatrix4fv_(locations[PREVIOUS_SCREEN], 1, GL_FALSE, tqaaprevscreenmatrix.a.v);
                }
                if(ambient) glUniform3f_(locations[AMBIENT], ambient[0]*scale, ambient[1]*scale, ambient[2]*scale);
                glUniform1i_(locations[CASCADE_MASK], cascademask);
                if(lit)
                {
                    const float *sun = getglobalparam("sunlightcolor")->fval;
                    glUniform3f_(locations[SUN_COLOR], sun[0]*scale, sun[1]*scale, sun[2]*scale);
                    if(debugmode == 14) glUniform1f_(locations[DEBUG_LIGHT_SCALE], ambient[3]);
                }
                if(cascademask)
                {
                    glUniformMatrix3fv_(locations[CSM_MATRIX], 1, GL_FALSE, getglobalparam("csmmatrix")->fval);
                    glUniform4fv_(locations[CSM_TC], cascades, getglobalparam("csmtc")->fval);
                    glUniform3fv_(locations[CSM_OFFSET], cascades, getglobalparam("csmoffset")->fval);
                    glUniform2fv_(locations[CSM_Z], 1, getglobalparam("csmz")->fval);
                    glUniform2fv_(locations[ATLAS_SCALE], 1, getglobalparam("shadowatlasscale")->fval);
                }
            };

            glBindImageTexture_(0, checkerboard ? checkerboardraw[frameparity] : result, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            const int scratchimages = split ? 3 : hybridsplit ? 2 : 0;
            auto dispatch = [&]() { glDispatchCompute_((tracewidth + 15)/16, (height + 15)/16, 1); };
            // Order image writes to targets reused across frames after earlier reads of those targets.
            glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
            {
                profiling::Scope timer(tracepass, timed);
                if(hybridsplit)
                {
                    {
                        profiling::Scope ssrtimer(RT_REFLECTION_SSR, timed);
                        loopi(2) glBindImageTexture_(1 + i, hitimages[i], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32UI);
                        glBindImageTexture_(fallbackmaskunit, fallbackmask, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8UI);
                        bindprogram(program);
                        dispatch();
                    }
                    // Make the mask and saved rays visible to fallback. Sampled counters share an SSBO.
                    glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | (collect ? GL_SHADER_STORAGE_BARRIER_BIT : 0));
                    profiling::Scope rttimer(RT_REFLECTION_FALLBACK, timed);
                    const Program &rt = traceprogram(fallback, false, rectangle, false, false, collect, 0);
                    loopi(scratchimages)
                        glBindImageTexture_(1 + i, hitimages[i], 0, GL_FALSE, 0, split ? GL_READ_WRITE : GL_READ_ONLY, GL_RGBA32UI);
                    glBindImageTexture_(fallbackmaskunit, fallbackmask, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8UI);
                    bindprogram(rt);
                    bindscene(rt.uniforms[SCENE]);
                    if(split) bindcoveragematerials();
                    else bindbindlessmaterials();
                    dispatch();
                }
                else
                {
                    loopi(scratchimages) glBindImageTexture_(1 + i, hitimages[i], 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA32UI);
                    bindprogram(program);
                    bindscene(program.uniforms[SCENE]);
                    if(tracemode == BATCHED_TRACE)
                    {
                        bindreflectionmaterials();
                        for(uint batch = 0; batch < batches; ++batch)
                        {
                            if(batch) glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | (collect ? GL_SHADER_STORAGE_BARRIER_BIT : 0));
                            bindreflectionbatch(program.uniforms[MATERIAL_RANGE], batch);
                            glUniform1i_(program.uniforms[FIRST], batch == 0);
                            glUniform1i_(program.uniforms[LAST], batch + 1 == batches);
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
                const Program &shade = hybridsplit ? traceprogram(FALLBACK_SHADE, false, rectangle, false, false, false, 0)
                                                   : traceprogram(BATCH_SHADE, multisampled, rectangle, tracedebug(), false, false, 0);
                bindprogram(shade);
                if(tracemode == COVERAGE_TRACE) bindreflectionmaterials();
                // Each pixel belongs to one shading batch. Scratch is read-only throughout shading.
                for(uint batch = 0; batch < batches; ++batch)
                {
                    bindreflectionbatch(shade.uniforms[MATERIAL_RANGE], batch);
                    dispatch();
                }
                glMemoryBarrier_(GL_TEXTURE_FETCH_BARRIER_BIT);
            }
            else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, REFLECTION_HANDLE_BINDING, 0);
            if(cascademask) glBindSampler_(shadowunit, 0);
            if(usebluenoise)
            {
                glActiveTexture_(GL_TEXTURE0 + noiseunit);
                glBindTexture(GL_TEXTURE_2D, 0);
            }
            if(collect)
            {
                statsfence = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                if(!statsfence) releasestats();
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING_COUNT, 0);
            }
            matrix4 projection;
            if(checkerboard || temporal) projection.muld(nojittermatrix, cammatrix);
            if(checkerboard)
            {
                profiling::Scope timer(RT_REFLECTION_RECONSTRUCT, timed);
                reconstructcheckerboard(sampling, projection, pixeloffset);
            }
            presentedtexture = temporal ? accumulatereflections(result, projection, pixeloffset, int(sampling), rough,
                                                                temporaldebug() ? debugmode : 0, timed) : result;
            if(totalscope >= 0) end(totalscope);
            glBindImageTexture_(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA16F);
            loopi(scratchimages) glBindImageTexture_(1 + i, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA32UI);
            if(hybridsplit) glBindImageTexture_(fallbackmaskunit, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8UI);
            for(uint binding = NODE_BINDING; binding < MATERIAL_BINDING_COUNT; ++binding)
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, binding, 0);
            glUseProgram_(GLuint(previousprogram));
            glActiveTexture_(GL_TEXTURE0);
            presentedbatches = batches;
            presentedkey = settings;
            presentedmode = tracemode;
            presentedstage = profilestage;
            presentedvariant = traversalvariant;
            presentedwide = reflectionwideblases();
            presentedrough = rough;
            presentedblue = usebluenoise;
            presented = true;
            batches = 0;
            return true;
        }

        unsigned int reflectiontexture()
        {
            return presented && !debugmode ? presentedtexture : 0;
        }

        bool reflectiondebugview()
        {
            if(mainmenu || !presented || !debugmode) return false;
            SETSHADER(hudrgb);
            glActiveTexture_(GL_TEXTURE0);
            GLint previous = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
            glBindTexture(GL_TEXTURE_2D, debugmode == 19 ? checkerboardraw[frameparity ^ 1] : presentedtexture);
            gle::colorf(1, 1, 1);
            debugquad(0, 0, hudw, hudh);
            glBindTexture(GL_TEXTURE_2D, GLuint(previous));
            hudshader->set();
            return true;
        }

        const char *reflectionprofile()
        {
            if(mainmenu || !presented) return NULL;
            static string summary;
            const char *const modes[] = { "Bindless", "Coverage + batched shading", "Batched traversal + shading" };
            string detail;
            if(rtreflectionstats && sampled && sampledkey == statsepoch)
            {
                const double success = counts[SCREEN_RAYS] ? 100.0*counts[SCREEN_HITS]/counts[SCREEN_RAYS] : 0.0;
                const double meantaps = counts[SCREEN_RAYS] ? double(counts[SCREEN_TAPS])/counts[SCREEN_RAYS] : 0.0;
                formatstring(detail, "Primary %u  SSR %u/%u (%.1f%%, %.1f taps)  ClosestHit %u  World hits %u  Env %u  Rejected %u",
                             counts[SOURCE_RAYS], counts[SCREEN_HITS], counts[SCREEN_RAYS], success, meantaps,
                             counts[BVH_RAYS], counts[BVH_HITS], counts[ENVIRONMENT_RAYS], counts[SCREEN_REJECTED]);
            }
            else formatstring(detail, "Ray statistics %s", !rtreflectionstats ? "off" :
                              (statsavailable ? "pending" : "unavailable"));
            const char *samplingmode = presentedkey & (1u << 3) ? "Hybrid FullRT" : (presentedkey & (1u << 2) ? "Hybrid" : "RT-only");
            const char *const stages[] = { "", "Ray generation", "Geometry", "Alpha acceptance", "Attributes", "Material", "Complete" };
            const char *stage = rtreflectionprofilestage && !presentedstage ? "Profile stage unavailable" : stages[presentedstage];
            const char *kernel = presentedwide ? "TinyBVH CWBVH" : "Binary BVH";
            const char *path = fallbackmask ? "Split" : (presentedkey & (1u << 2) ? "Combined" : "");
            formatstring(summary, "%s  %s  %s  %s  Blue Noise %s  %u batches  %s  %s  %s", modes[presentedmode], samplingmode, path,
                         presentedrough ? "Rough" : "Mirror", presentedblue ? "on" : "off",
                         presentedmode == BINDLESS_TRACE ? 0 : presentedbatches, stage, kernel, detail);
            return summary;
        }

        const char *reflectionresolutionprofile()
        {
            if(mainmenu || !presented) return NULL;
            static string summary;
            const bool checkerboard = checkerboardraw[0] != 0;
            const unsigned long long pixels = static_cast<unsigned long long>(width) * height;
            // After reconstruction, frameparity is the parity for the next frame.
            const unsigned long long candidates = checkerboard ? (pixels + frameparity)/2 : pixels;
            const double tracepixels = double(tracewidth) * height;
            const int scratchbytes = (hitimages[0] ? rayimagebytes : 0) + (hitimages[2] ? 16 : 0) + (fallbackmask ? maskbytes : 0);
            const double bytes = 8.0 * pixels + (checkerboard ? 16.0 * tracepixels : 0.0) + scratchbytes * tracepixels +
                                 (statsbuffer ? sizeof(counts) : 0) + (bluenoisetexture ? noisesize * noisesize : 0) + reflectiontemporalbytes();
            formatstring(summary, "Reflection trace %d x %d  Reconstruction %d x %d  %llu candidate rays  %.1f KiB VRAM",
                         tracewidth, height, width, height, candidates, bytes/1024.0);
            return summary;
        }

        const char *reflectionworkprofile()
        {
            if(mainmenu || !presented || !rtreflectionstats || !sampled || sampledkey != statsepoch || !counts[BVH_RAYS]) return NULL;
            static string summary;
            const auto perquery = [&](Counter counter) { return double(worktotal(counter))/counts[BVH_RAYS]; };
            formatstring(summary,
                         "Per query: Static %.1f  TLAS %.1f  BLAS %.1f  Entries %.1f  Transforms %.1f  Bounds %.1f  Triangles %.1f"
                         "  Accept %.2f  Cutout %.2f  Reject %.2f  Stack %u/%u words  Overflows %llu",
                         perquery(STATIC_NODES), perquery(TLAS_NODES), perquery(BLAS_NODES), perquery(BLAS_ENTRIES),
                         perquery(BLAS_TRANSFORMS), perquery(BOUNDS_TESTS),
                         perquery(TRIANGLE_TESTS), perquery(ACCEPTANCE_TESTS), perquery(CUTOUT_TESTS), perquery(REJECTED_HITS),
                         counts[STACK_PEAK], stackcapacity[presentedvariant], static_cast<unsigned long long>(worktotal(STACK_OVERFLOWS)));
            return summary;
        }

        ICOMMAND(rtreflectionwork, "", (),
        {
            const char *work = reflectionworkprofile();
            conoutf("%s", work ? work : "No reflection traversal statistics sample available");
        });

        void cleanupreflections()
        {
            releasetextures();
            cleanupreflectiontemporal();
            releasebluenoise();
            releasereflectionmaterials();
            for(auto &traversal : traceprograms) for(auto &screen : traversal) for(auto &kind : screen.regular)
            for(auto &multisampled : kind) for(auto &rectangle : multisampled)
            for(auto &debug : rectangle) for(auto &noise : debug) for(Program &program : noise)
            {
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
            for(auto &multisampled : checkerboardprograms) for(Program &program : multisampled)
            {
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
            for(auto &traversal : traceprograms) for(auto &screen : traversal) for(auto &stage : screen.profile)
            for(auto &multisampled : stage) for(auto &rectangle : multisampled)
            for(auto &noise : rectangle) for(Program &program : noise)
            {
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
            releasestats();
            batches = 0;
            nextsample = 0;
            checked = presented = sampled = false;
        }
    }
}
