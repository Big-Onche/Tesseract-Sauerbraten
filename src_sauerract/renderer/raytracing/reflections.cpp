#include "../../engine/engine.h"
#include "raytracing.h"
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
                SCENE, MATRIX, CAMERA, FAR_PLANE, PIXEL_OFFSET, DEPTH_FORMAT, FIRST, LAST, COLLECT,
                LIT, SUN_COLOR, AMBIENT, CASCADE_MASK, CSM_MATRIX, CSM_TC, CSM_OFFSET, CSM_Z, ATLAS_SCALE,
                HYBRID, FULL_RT, ROUGH_SPEC, VIEW_PROJECTION, VIEWPORT, NEAR_PLANE, TRACE_TIME, PACKED_NORMAL,
                DEBUG, MOTION_VALID, PREVIOUS_SCREEN, DEBUG_WORLD, DEBUG_LIGHT_SCALE, DEBUG_HDR_GAMMA,
                HALF_WIDTH, FRAME_PARITY, CURRENT_PROJECTION, PREVIOUS_PROJECTION, UNIFORM_COUNT
            };
            enum Counter { SOURCE_RAYS, SCREEN_RAYS, SCREEN_HITS, BVH_RAYS, ENVIRONMENT_RAYS, BVH_HITS, SCREEN_TAPS, SCREEN_REJECTED, COUNTER_COUNT };
            constexpr int skyunit = MATERIAL_TEXTURE_UNITS + 3, shadowunit = skyunit + 1, noiseunit = shadowunit + 1;
            constexpr int noisesize = 1024;
            const char *const noisepath = "candela/Source/Res/bluenoise_hr.png";
            const char *const uniformnames[UNIFORM_COUNT] =
            {
                "rtSceneBase", "rtWorldMatrix", "rtCamera", "rtFarPlane", "rtPixelOffset", "rtDepthFormat", "rtFirstBatch", "rtLastBatch",
                "rtCollectStats", "rtLit", "rtSunColor", "rtAmbient", "rtCascadeMask", "csmmatrix", "csmtc", "csmoffset", "csmz",
                "shadowatlasscale", "rtHybrid", "rtFullRT", "rtRoughSpec", "rtViewProjection", "rtViewport", "rtNearPlane",
                "rtTraceTime", "rtPackedNormal", "rtDebug", "rtMotionValid", "rtPreviousScreen", "rtDebugWorld", "rtDebugLightScale",
                "rtDebugHDRGamma", "rtHalfWidth", "rtFrameParity", "rtCurrentProjection", "rtPreviousProjection"
            };
            struct Program
            {
                GLuint name;
                GLint uniforms[UNIFORM_COUNT];
                bool attempted;
            };
            Program programs[2][2][2][2], checkerboardprograms[2][2];
            GLuint result, presentedtexture, checkerboardraw[2], bestdistance, statsbuffer, bluenoisetexture;
            int width, height, tracewidth, viewportwidth, viewportheight, frameparity, nextsample, debugmode, pendingdebug, sampleddebug;
            uint batches, presentedbatches;
            bool checked, available, presented, sampled, debugworld, pendingdebugworld, sampleddebugworld;
            bool bluenoisesupported, bluenoiseattempted, usebluenoise, historyvalid, temporal;
            int historysamples, historydepthformat;
            matrix4 previousprojection;
            profiling::Pass pendingpass, sampledpass, presentedpass, historypass;
            uint counts[COUNTER_COUNT];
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

            void releasetextures()
            {
                if(result) glDeleteTextures(1, &result);
                if(bestdistance) glDeleteTextures(1, &bestdistance);
                releasecheckerboard();
                result = bestdistance = 0;
                width = height = tracewidth = viewportwidth = viewportheight = 0;
                presented = false;
            }

            bool load(Program &program, bool multisampled, bool rectangle, bool debug, bool bluenoise)
            {
                if(program.attempted) return program.name != 0;
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/reflections.cfg")) return false;
                const char *source = getalias("rtreflectionsource");
                if(!source || !*source) return false;
                const char *sources[] =
                {
                    "#version 430\n", multisampled ? "#define RT_REFLECTION_MSAA\n" : "",
                    rectangle ? "#define RT_REFLECTION_RECT_SHADOW\n" : "", debug ? "#define RT_REFLECTION_DEBUG\n" : "",
                    bluenoise ? "#define RT_REFLECTION_BLUE_NOISE\n" : "", source
                };
                program.name = compilecomputeprogram(debug ? "Reflection diagnostics" : "TinyBVH reflections",
                                                     sources, sizeof(sources)/sizeof(sources[0]));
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
                glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, format == GL_R32F ? GL_RED : GL_RGBA, GL_FLOAT, NULL);
            }

            bool preparetextures(bool scratch, bool checkerboard)
            {
                const int w = (vieww + 1)/2, h = (viewh + 1)/2;
                const int packedwidth = checkerboard ? (w + 1)/2 : w;
                if(result && viewportwidth == vieww && viewportheight == viewh && (bestdistance != 0) == scratch &&
                   tracewidth == packedwidth && (checkerboardraw[0] != 0) == checkerboard) return true;
                sampled = false;
                if(statsfence) releasestats();
                if(!checkerboard) releasecheckerboard();
                if(viewportwidth != vieww || viewportheight != viewh) historyvalid = false;
                if(!scratch && bestdistance)
                {
                    glDeleteTextures(1, &bestdistance);
                    bestdistance = 0;
                }
                glActiveTexture_(GL_TEXTURE0 + skyunit);
                for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
                {
                    if(glerr) glerror(__FILE__, __LINE__, error);
                }
                if(!result || width != w || height != h) allocatetexture(result, GL_RGBA16F, w, h);
                const bool tracesizediffers = tracewidth != packedwidth || height != h;
                if(scratch && (!bestdistance || tracesizediffers)) allocatetexture(bestdistance, GL_R32F, packedwidth, h);
                if(checkerboard && (!checkerboardraw[0] || tracesizediffers))
                    for(GLuint &raw : checkerboardraw) allocatetexture(raw, GL_RGBA16F, packedwidth, h);
                glBindTexture(GL_TEXTURE_2D, 0);
                glActiveTexture_(GL_TEXTURE0);
                const GLenum error = glGetError();
                if(error != GL_NO_ERROR || !result || (scratch && !bestdistance) || (checkerboard && (!checkerboardraw[0] || !checkerboardraw[1])))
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

            void reconstructcheckerboard(profiling::Pass pass, const matrix4 &projection, const vec2 &pixeloffset)
            {
                const Program &program = checkerboardprograms[msaasamples != 0][checkerboarddebug()];
                const GLint *locations = program.uniforms;
                const bool reuse = historyvalid && historypass == pass && historysamples == msaasamples && historydepthformat == gdepthformat;
                glUseProgram_(program.name);
                glUniformMatrix4fv_(locations[MATRIX], 1, GL_FALSE, worldmatrix.a.v);
                glUniformMatrix4fv_(locations[CURRENT_PROJECTION], 1, GL_FALSE, projection.a.v);
                if(reuse) glUniformMatrix4fv_(locations[PREVIOUS_PROJECTION], 1, GL_FALSE, previousprojection.a.v);
                glUniform3fv_(locations[CAMERA], 1, camera1->o.v);
                glUniform1f_(locations[NEAR_PLANE], nearplane);
                glUniform1f_(locations[FAR_PLANE], float(farplane));
                glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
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
                historypass = pass;
                historysamples = msaasamples;
                historydepthformat = gdepthformat;
                historyvalid = true;
                frameparity ^= 1;
            }

            bool samplestats(profiling::Pass pass)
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
                        sampledpass = pendingpass;
                        sampleddebug = pendingdebug;
                        sampleddebugworld = pendingdebugworld;
                    }
                    else releasestats();
                }
                if(!profiling::recordingframe ||
                   (pass == pendingpass && debugmode == pendingdebug && debugworld == pendingdebugworld && totalmillis < nextsample) ||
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
                pendingpass = pass;
                pendingdebug = debugmode;
                pendingdebugworld = debugworld;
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
        VARP(rtreflectionfullrt, 0, 0, 1);
        VARP(rtreflectionrough, 0, 1, 1);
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
            debugmode = rtreflectiondebug;
            const bool debug = tracedebug();
            debugworld = debug && rtreflectiondebugbvh;
            // Use the same material batches in every sampling mode.
            const uint count = preparematerials(REFLECTION_MATERIAL_TEXTURES);
            if(!count)
            {
                invalidatereflectionhistory();
                return false;
            }
            if(!rtreflectionhybrid) releasebluenoise();
            usebluenoise = rtreflectionhybrid && rtreflectionbluenoise && preparebluenoise();
            if(usebluenoise && !load(programs[multisampled][rectangle][debug][true], multisampled, rectangle, debug, true))
            {
                releasebluenoise();
                bluenoiseattempted = true;
                conoutf(CON_WARN, "Could not load the reflection Blue Noise shader. Using hash sampling.");
            }
            if(!usebluenoise && !load(programs[multisampled][rectangle][debug][false], multisampled, rectangle, debug, false))
            {
                invalidatereflectionhistory();
                return false;
            }
            const bool checkerboard = rtreflectioncheckerboard && !debug && loadcheckerboard(multisampled, checkerboarddebug());
            if(!preparetextures(count > 1, checkerboard) && (!checkerboard || !preparetextures(count > 1, false)))
            {
                invalidatereflectionhistory();
                return false;
            }
            if(!checkerboardraw[0] && !debug && !temporaldebug()) debugmode = 0;
            temporal = (!debugmode || temporaldebug()) && preparereflectiontemporal(temporaldebug());
            if(!temporal)
            {
                invalidatereflectiontemporal();
                if(temporaldebug())
                {
                    debugmode = 0;
                    temporal = preparereflectiontemporal(false);
                }
            }
            batches = count;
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
            const Program &program = programs[msaasamples != 0][shadowatlastarget == GL_TEXTURE_RECTANGLE][tracedebug()][usebluenoise];
            const GLint *locations = program.uniforms;
            const GLuint inputs[] = { msaasamples ? msdepthtex : gdepthtex, msaasamples ? msnormaltex : gnormaltex,
                                       msaasamples ? mscolortex : gcolortex };
            const GLenum target = msaasamples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            const bool checkerboard = checkerboardraw[0] != 0;
            const vec2 pixeloffset = msaasamples && !msaapositions.empty() ? msaapositions[0] : vec2(0.5f, 0.5f);
            GLint previousprogram = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &previousprogram);

            const bool lit = !rtreflectionunlit || debugmode == 7 || debugmode == 8 || debugmode == 11 || debugmode == 13 || debugmode == 14;
            const bool hybrid = rtreflectionhybrid != 0, fullrt = hybrid && rtreflectionfullrt != 0;
            const bool rough = hybrid && rtreflectionrough != 0;
            using namespace profiling;
            static const Pass hybridpasses[2][2][2][2] =
            {
                {
                    { { RT_REFLECTIONS_HYBRID, RT_REFLECTIONS_HYBRID_UNLIT }, { RT_REFLECTIONS_FULL_RT, RT_REFLECTIONS_FULL_RT_UNLIT } },
                    { { RT_REFLECTIONS_HYBRID_BLUE, RT_REFLECTIONS_HYBRID_BLUE_UNLIT },
                      { RT_REFLECTIONS_FULL_RT_BLUE, RT_REFLECTIONS_FULL_RT_BLUE_UNLIT } }
                },
                {
                    { { RT_REFLECTIONS_HYBRID_ROUGH, RT_REFLECTIONS_HYBRID_ROUGH_UNLIT },
                      { RT_REFLECTIONS_FULL_RT_ROUGH, RT_REFLECTIONS_FULL_RT_ROUGH_UNLIT } },
                    { { RT_REFLECTIONS_HYBRID_ROUGH_BLUE, RT_REFLECTIONS_HYBRID_ROUGH_BLUE_UNLIT },
                      { RT_REFLECTIONS_FULL_RT_ROUGH_BLUE, RT_REFLECTIONS_FULL_RT_ROUGH_BLUE_UNLIT } }
                }
            };
            const Pass pass = hybrid ? hybridpasses[rough][usebluenoise][fullrt][!lit] : (lit ? RT_REFLECTIONS : RT_REFLECTIONS_UNLIT);
            const bool collect = samplestats(pass);
            static const Pass totalpasses[2][2] =
            {
                { RT_REFLECTION_TOTAL, RT_REFLECTION_TOTAL_CHECKERBOARD },
                { RT_REFLECTION_TOTAL_TEMPORAL, RT_REFLECTION_TOTAL_CHECKERBOARD_TEMPORAL }
            };
            const int totalscope = !debugmode && recordingframe ? begin(totalpasses[temporal][checkerboard]) : -1;
            {
                profiling::Scope timer(checkerboard ? RT_REFLECTION_TRACE_CHECKERBOARD : pass, !debugmode);
                loopi(3)
                {
                    glActiveTexture_(GL_TEXTURE0 + MATERIAL_TEXTURE_UNITS + i);
                    glBindTexture(target, inputs[i]);
                }
                glActiveTexture_(GL_TEXTURE0 + skyunit);
                glBindTexture(GL_TEXTURE_CUBE_MAP, lookupenvmap(EMID_SKY));
                glUseProgram_(program.name);
                glUniform1i_(locations[LIT], lit);
                glUniform1i_(locations[HYBRID], hybrid);
                glUniform1i_(locations[ROUGH_SPEC], rough);
                glUniform1i_(locations[PACKED_NORMAL], usepacknorm());
                glUniform1i_(locations[HALF_WIDTH], checkerboard ? width : 0);
                glUniform1i_(locations[FRAME_PARITY], frameparity);
                if(usebluenoise)
                {
                    glActiveTexture_(GL_TEXTURE0 + noiseunit);
                    glBindSampler_(noiseunit, 0);
                    glBindTexture(GL_TEXTURE_2D, bluenoisetexture);
                }
                if(hybrid)
                {
                    glUniform1i_(locations[FULL_RT], fullrt);
                    glUniformMatrix4fv_(locations[VIEW_PROJECTION], 1, GL_FALSE, camprojmatrix.a.v);
                    glUniform2f_(locations[VIEWPORT], float(vieww), float(viewh));
                    glUniform1f_(locations[NEAR_PLANE], nearplane);
                    glUniform1f_(locations[TRACE_TIME], float(totalmillis)*0.001f);
                }
                if(tracedebug())
                {
                    glUniform1i_(locations[DEBUG], debugmode);
                    glUniform1i_(locations[DEBUG_WORLD], debugworld);
                    if(debugmode == 16) glUniform1f_(locations[DEBUG_HDR_GAMMA], hdrgamma);
                    const bool motionvalid = debugmode == 5 && tqaa && tqaaframe > 0;
                    glUniform1i_(locations[MOTION_VALID], motionvalid);
                    if(motionvalid) glUniformMatrix4fv_(locations[PREVIOUS_SCREEN], 1, GL_FALSE, tqaaprevscreenmatrix.a.v);
                }
                uint cascademask = 0;
                int cascades = 0;
                if(lit || rough)
                {
                    cascademask = bindreflectionlighting(shadowunit, cascades, lit);
                    const float *ambient = getglobalparam("lightscale")->fval;
                    // The deferred reflection composite applies lightscale.a to radiance.
                    const float scale = 1.0f/ambient[3];
                    glUniform3f_(locations[AMBIENT], ambient[0]*scale, ambient[1]*scale, ambient[2]*scale);
                    if(lit)
                    {
                        glUniform1i_(locations[CASCADE_MASK], cascademask);
                        const float *sun = getglobalparam("sunlightcolor")->fval;
                        glUniform3f_(locations[SUN_COLOR], sun[0]*scale, sun[1]*scale, sun[2]*scale);
                        if(debugmode == 14) glUniform1f_(locations[DEBUG_LIGHT_SCALE], ambient[3]);
                    }
                }
                if(cascademask)
                {
                    glUniformMatrix3fv_(locations[CSM_MATRIX], 1, GL_FALSE, getglobalparam("csmmatrix")->fval);
                    glUniform4fv_(locations[CSM_TC], cascades, getglobalparam("csmtc")->fval);
                    glUniform3fv_(locations[CSM_OFFSET], cascades, getglobalparam("csmoffset")->fval);
                    glUniform2fv_(locations[CSM_Z], 1, getglobalparam("csmz")->fval);
                    glUniform2fv_(locations[ATLAS_SCALE], 1, getglobalparam("shadowatlasscale")->fval);
                }
                glUniformMatrix4fv_(locations[MATRIX], 1, GL_FALSE, worldmatrix.a.v);
                glUniform3fv_(locations[CAMERA], 1, camera1->o.v);
                glUniform1f_(locations[FAR_PLANE], float(farplane));
                glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
                glUniform1i_(locations[DEPTH_FORMAT], gdepthformat);
                bindscene(locations[SCENE]);
                glBindImageTexture_(0, checkerboard ? checkerboardraw[frameparity] : result, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA16F);
                if(bestdistance) glBindImageTexture_(1, bestdistance, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32F);
                glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                for(uint batch = 0; batch < batches; ++batch)
                {
                    const bool last = batch + 1 == batches;
                    bindmaterialbatch(program.name, batch);
                    glUniform1i_(locations[FIRST], batch == 0);
                    glUniform1i_(locations[LAST], last);
                    glUniform1i_(locations[COLLECT], collect);
                    glDispatchCompute_((tracewidth + 15)/16, (height + 15)/16, 1);
                    GLbitfield barriers = last ? GL_TEXTURE_FETCH_BARRIER_BIT : GL_SHADER_IMAGE_ACCESS_BARRIER_BIT;
                    if(collect) barriers |= last ? GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT : GL_SHADER_STORAGE_BARRIER_BIT;
                    glMemoryBarrier_(barriers);
                }
                if(cascademask) glBindSampler_(shadowunit, 0);
                if(usebluenoise)
                {
                    glActiveTexture_(GL_TEXTURE0 + noiseunit);
                    glBindTexture(GL_TEXTURE_2D, 0);
                }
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
                profiling::Scope timer(RT_REFLECTION_RECONSTRUCT, !debugmode);
                reconstructcheckerboard(pass, projection, pixeloffset);
            }
            presentedtexture = temporal ? accumulatereflections(result, projection, pixeloffset, 2 * pass + checkerboard, rough,
                                                                temporaldebug() ? debugmode : 0) : result;
            if(totalscope >= 0) end(totalscope);
            glBindImageTexture_(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA16F);
            if(bestdistance) glBindImageTexture_(1, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32F);
            for(uint binding = NODE_BINDING; binding < MATERIAL_BINDING_COUNT; ++binding)
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, binding, 0);
            glUseProgram_(GLuint(previousprogram));
            glActiveTexture_(GL_TEXTURE0);
            presentedbatches = batches;
            presentedpass = pass;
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
            const int noisekib = bluenoisetexture ? noisesize*noisesize/1024 : 0;
            const bool checkerboard = checkerboardraw[0] != 0;
            const int pixels = checkerboard ? (width*height + (frameparity == 1 ? 1 : 0))/2 : width*height;
            const double rawbytes = checkerboard ? 16.0*tracewidth*height : 0.0;
            const double extra = (rawbytes - (bestdistance ? 4.0*(width - tracewidth)*height : 0.0))/1024;
            const double temporalkib = reflectiontemporalbytes()/1024.0;
            const double kib = (8.0*width*height + rawbytes + (bestdistance ? 4.0*tracewidth*height : 0.0) +
                                (statsbuffer ? sizeof(counts) : 0))/1024 + noisekib + temporalkib;
            if(sampled && sampledpass == presentedpass && sampleddebug == debugmode && sampleddebugworld == debugworld)
            {
                const double success = counts[SCREEN_RAYS] ? 100.0*counts[SCREEN_HITS]/counts[SCREEN_RAYS] : 0.0;
                const double meantaps = counts[SCREEN_RAYS] ? double(counts[SCREEN_TAPS])/counts[SCREEN_RAYS] : 0.0;
                formatstring(summary, "Reflections %dx%d  %d pixels  %u batches  Primary %u  SSR %u/%u (%.1f%%)  BVH %u queries / %u hits"
                                      "  Env %u  %.1f taps/ray  %u rejected  %.1f KiB (+%.1f checkerboard, %d noise, %.1f temporal)",
                             tracewidth, height, pixels, presentedbatches, counts[SOURCE_RAYS], counts[SCREEN_HITS], counts[SCREEN_RAYS], success,
                             counts[BVH_RAYS], counts[BVH_HITS], counts[ENVIRONMENT_RAYS], meantaps, counts[SCREEN_REJECTED],
                             kib, extra, noisekib, temporalkib);
            }
            else formatstring(summary, "Reflections %dx%d  %d pixels  %u batches  %.1f KiB (+%.1f checkerboard, %d noise, %.1f temporal)  ray statistics %s",
                              tracewidth, height, pixels, presentedbatches, kib, extra, noisekib, temporalkib,
                              bufferstorage && glMapBufferRange_ && fencesync && pollsync && deletesync ? "pending" : "unavailable");
            return summary;
        }

        void cleanupreflections()
        {
            releasetextures();
            cleanupreflectiontemporal();
            releasebluenoise();
            for(auto &multisampled : programs) for(auto &rectangle : multisampled) for(auto &debug : rectangle) for(Program &program : debug)
            {
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
            for(auto &multisampled : checkerboardprograms) for(Program &program : multisampled)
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
