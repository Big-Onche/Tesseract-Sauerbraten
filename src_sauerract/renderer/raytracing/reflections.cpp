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
                DEBUG, MOTION_VALID, PREVIOUS_SCREEN, DEBUG_WORLD, DEBUG_LIGHT_SCALE, DEBUG_HDR_GAMMA, UNIFORM_COUNT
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
                "rtDebugHDRGamma"
            };
            struct Program
            {
                GLuint name;
                GLint uniforms[UNIFORM_COUNT];
                bool attempted;
            };
            Program programs[2][2][2][2];
            GLuint result, bestdistance, statsbuffer, bluenoisetexture;
            int width, height, nextsample, debugmode, pendingdebug, sampleddebug;
            uint batches, presentedbatches;
            bool checked, available, presented, sampled, debugworld, pendingdebugworld, sampleddebugworld;
            bool bluenoisesupported, bluenoiseattempted, usebluenoise;
            profiling::Pass pendingpass, sampledpass, presentedpass;
            uint counts[COUNTER_COUNT];
            uint *mappedstats;
            GLsync statsfence;
            typedef void (APIENTRYP BufferStorage)(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags);
            BufferStorage bufferstorage;
            PFNGLFENCESYNCPROC fencesync;
            PFNGLCLIENTWAITSYNCPROC pollsync;
            PFNGLDELETESYNCPROC deletesync;

            void releasestats()
            {
                if(statsfence) deletesync(statsfence);
                if(statsbuffer) glDeleteBuffers_(1, &statsbuffer);
                statsfence = NULL;
                statsbuffer = 0;
                mappedstats = NULL;
            }

            void releasetextures()
            {
                if(result) glDeleteTextures(1, &result);
                if(bestdistance) glDeleteTextures(1, &bestdistance);
                result = bestdistance = 0;
                width = height = 0;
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

            bool preparetextures(int w, int h, bool scratch)
            {
                if(result && width == w && height == h && (bestdistance != 0) == scratch) return true;
                presented = sampled = false;
                if(statsfence) releasestats();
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
                if(scratch && (!bestdistance || width != w || height != h)) allocatetexture(bestdistance, GL_R32F, w, h);
                glBindTexture(GL_TEXTURE_2D, 0);
                glActiveTexture_(GL_TEXTURE0);
                if(!result || (scratch && !bestdistance) || glGetError() != GL_NO_ERROR)
                {
                    releasetextures();
                    return false;
                }
                width = w;
                height = h;
                return true;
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
        VARFP(rtreflectionbluenoise, 0, 0, 1,
        {
            if(!rtreflectionbluenoise) releasebluenoise();
        });
        VAR(rtreflectiondebug, 0, 0, 16);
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
            if(!reflectionsupported() || pbrspecularscale <= 0.0f || vieww <= 0 || viewh <= 0) return false;
            const bool multisampled = msaasamples != 0, rectangle = shadowatlastarget == GL_TEXTURE_RECTANGLE;
            debugmode = rtreflectiondebug;
            const bool debug = debugmode != 0;
            debugworld = debug && rtreflectiondebugbvh;
            // Use the same material batches in every sampling mode.
            const uint count = preparematerials(REFLECTION_MATERIAL_TEXTURES);
            if(!count) return false;
            if(!rtreflectionhybrid) releasebluenoise();
            usebluenoise = rtreflectionhybrid && rtreflectionbluenoise && preparebluenoise();
            if(usebluenoise && !load(programs[multisampled][rectangle][debug][true], multisampled, rectangle, debug, true))
            {
                releasebluenoise();
                bluenoiseattempted = true;
                conoutf(CON_WARN, "Could not load the reflection Blue Noise shader. Using hash sampling.");
            }
            if((!usebluenoise && !load(programs[multisampled][rectangle][debug][false], multisampled, rectangle, debug, false)) ||
               !preparetextures((vieww + 1)/2, (viewh + 1)/2, count > 1)) return false;
            batches = count;
            return true;
        }

        bool reflectionspending()
        {
            return batches != 0;
        }

        bool tracereflections()
        {
            if(!batches) return false;
            const Program &program = programs[msaasamples != 0][shadowatlastarget == GL_TEXTURE_RECTANGLE][debugmode != 0][usebluenoise];
            const GLint *locations = program.uniforms;
            const GLuint inputs[] = { msaasamples ? msdepthtex : gdepthtex, msaasamples ? msnormaltex : gnormaltex,
                                       msaasamples ? mscolortex : gcolortex };
            const GLenum target = msaasamples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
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
            {
                profiling::Scope timer(pass, !debugmode);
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
                if(debugmode)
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
                const vec2 pixeloffset = msaasamples && !msaapositions.empty() ? msaapositions[0] : vec2(0.5f, 0.5f);
                glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
                glUniform1i_(locations[DEPTH_FORMAT], gdepthformat);
                bindscene(locations[SCENE]);
                glBindImageTexture_(0, result, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA16F);
                if(bestdistance) glBindImageTexture_(1, bestdistance, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32F);
                glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                for(uint batch = 0; batch < batches; ++batch)
                {
                    const bool last = batch + 1 == batches;
                    bindmaterialbatch(program.name, batch);
                    glUniform1i_(locations[FIRST], batch == 0);
                    glUniform1i_(locations[LAST], last);
                    const bool firststats = collect && hybrid && batch == 0;
                    glUniform1i_(locations[COLLECT], firststats || (collect && last));
                    glDispatchCompute_((width + 15)/16, (height + 15)/16, 1);
                    GLbitfield barriers = last ? GL_TEXTURE_FETCH_BARRIER_BIT : GL_SHADER_IMAGE_ACCESS_BARRIER_BIT;
                    if(firststats && !last) barriers |= GL_SHADER_STORAGE_BARRIER_BIT;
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
            return presented && !debugmode ? result : 0;
        }

        bool reflectiondebugview()
        {
            if(mainmenu || !presented || !debugmode) return false;
            SETSHADER(hudrgb);
            glActiveTexture_(GL_TEXTURE0);
            GLint previous = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
            glBindTexture(GL_TEXTURE_2D, result);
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
            const double kib = (double(width)*height*(bestdistance ? 12 : 8) + (statsbuffer ? sizeof(counts) : 0))/1024 + noisekib;
            if(sampled && sampledpass == presentedpass && sampleddebug == debugmode && sampleddebugworld == debugworld)
            {
                const double success = counts[SCREEN_RAYS] ? 100.0*counts[SCREEN_HITS]/counts[SCREEN_RAYS] : 0.0;
                const double meantaps = counts[SCREEN_RAYS] ? double(counts[SCREEN_TAPS])/counts[SCREEN_RAYS] : 0.0;
                formatstring(summary, "Reflections  %dx%d  %u batches  Primary %u  SSR %u/%u (%.1f%%)  BVH %u/%u (rays/hits)"
                                      "  Env %u  %.1f taps/ray  %u rejected  %.1f KiB (+%d noise)",
                             width, height, presentedbatches, counts[SOURCE_RAYS], counts[SCREEN_HITS], counts[SCREEN_RAYS], success,
                             counts[BVH_RAYS], counts[BVH_HITS], counts[ENVIRONMENT_RAYS], meantaps, counts[SCREEN_REJECTED], kib, noisekib);
            }
            else formatstring(summary, "Reflections  %dx%d  %u batches  %.1f KiB (+%d noise)  ray statistics %s",
                              width, height, presentedbatches, kib, noisekib,
                              bufferstorage && glMapBufferRange_ && fencesync && pollsync && deletesync ? "pending" : "unavailable");
            return summary;
        }

        void cleanupreflections()
        {
            releasetextures();
            releasebluenoise();
            for(auto &multisampled : programs) for(auto &rectangle : multisampled) for(auto &debug : rectangle) for(Program &program : debug)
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
