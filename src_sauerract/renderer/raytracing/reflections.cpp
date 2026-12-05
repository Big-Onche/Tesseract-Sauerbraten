#include "../../engine/engine.h"
#include "raytracing.h"
#include "../profiler.h"
#include "../renderer.h"

extern GlobalShaderParamState *getglobalparam(const char *name);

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
                LIT, SUN_COLOR, AMBIENT, CASCADE_MASK, CSM_MATRIX, CSM_TC, CSM_OFFSET, CSM_Z, ATLAS_SCALE, UNIFORM_COUNT
            };
            constexpr int skyunit = MATERIAL_TEXTURE_UNITS + 3, shadowunit = skyunit + 1;
            const char *const uniformnames[UNIFORM_COUNT] =
            {
                "rtSceneBase", "rtWorldMatrix", "rtCamera", "rtFarPlane", "rtPixelOffset", "rtDepthFormat", "rtFirstBatch", "rtLastBatch",
                "rtCollectStats", "rtLit", "rtSunColor", "rtAmbient", "rtCascadeMask", "csmmatrix", "csmtc", "csmoffset", "csmz",
                "shadowatlasscale"
            };
            struct Program
            {
                GLuint name;
                GLint uniforms[UNIFORM_COUNT];
                bool attempted;
            };
            Program programs[2][2];
            GLuint result, bestdistance, statsbuffer;
            int width, height, nextsample;
            uint batches, presentedbatches;
            bool checked, available, presented, sampled;
            uint counts[2];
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

            bool load(Program &program, bool multisampled, bool rectangle)
            {
                if(program.attempted) return program.name != 0;
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/reflections.cfg")) return false;
                const char *source = getalias("rtreflectionsource");
                if(!source || !*source) return false;
                const char *sources[] =
                {
                    "#version 430\n", multisampled ? "#define RT_REFLECTION_MSAA\n" : "",
                    rectangle ? "#define RT_REFLECTION_RECT_SHADOW\n" : "", source
                };
                program.name = compilecomputeprogram("TinyBVH reflections", sources, 4);
                if(!program.name) return false;
                loopi(UNIFORM_COUNT) program.uniforms[i] = glGetUniformLocation_(program.name, uniformnames[i]);
                return true;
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

            bool samplestats()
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
                    }
                    else releasestats();
                }
                if(!profiling::recordingframe || totalmillis < nextsample || !bufferstorage || !glMapBufferRange_ ||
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
                mappedstats[0] = mappedstats[1] = 0;
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING_COUNT, statsbuffer);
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
            // Use the same material batches in both profiler modes.
            const uint count = preparematerials(REFLECTION_MATERIAL_TEXTURES);
            if(!count || !load(programs[multisampled][rectangle], multisampled, rectangle) ||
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
            const Program &program = programs[msaasamples != 0][shadowatlastarget == GL_TEXTURE_RECTANGLE];
            const GLint *locations = program.uniforms;
            const GLuint inputs[] = { msaasamples ? msdepthtex : gdepthtex, msaasamples ? msnormaltex : gnormaltex,
                                       msaasamples ? mscolortex : gcolortex };
            const GLenum target = msaasamples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            GLint previousprogram = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &previousprogram);

            const bool collect = samplestats();
            const bool lit = !rtreflectionunlit;
            {
                profiling::Scope timer(lit ? profiling::RT_REFLECTIONS : profiling::RT_REFLECTIONS_UNLIT);
                loopi(3)
                {
                    glActiveTexture_(GL_TEXTURE0 + MATERIAL_TEXTURE_UNITS + i);
                    glBindTexture(target, inputs[i]);
                }
                glActiveTexture_(GL_TEXTURE0 + skyunit);
                glBindTexture(GL_TEXTURE_CUBE_MAP, lookupenvmap(EMID_SKY));
                glUseProgram_(program.name);
                glUniform1i_(locations[LIT], lit);
                uint cascademask = 0;
                if(lit)
                {
                    int cascades = 0;
                    cascademask = bindreflectionlighting(shadowunit, cascades);
                    glUniform1i_(locations[CASCADE_MASK], cascademask);
                    const float *ambient = getglobalparam("lightscale")->fval, *sun = getglobalparam("sunlightcolor")->fval;
                    // The deferred reflection composite applies lightscale.a to radiance.
                    const float scale = 1.0f/ambient[3];
                    glUniform3f_(locations[AMBIENT], ambient[0]*scale, ambient[1]*scale, ambient[2]*scale);
                    glUniform3f_(locations[SUN_COLOR], sun[0]*scale, sun[1]*scale, sun[2]*scale);
                    if(cascademask)
                    {
                        glUniformMatrix3fv_(locations[CSM_MATRIX], 1, GL_FALSE, getglobalparam("csmmatrix")->fval);
                        glUniform4fv_(locations[CSM_TC], cascades, getglobalparam("csmtc")->fval);
                        glUniform3fv_(locations[CSM_OFFSET], cascades, getglobalparam("csmoffset")->fval);
                        glUniform2fv_(locations[CSM_Z], 1, getglobalparam("csmz")->fval);
                        glUniform2fv_(locations[ATLAS_SCALE], 1, getglobalparam("shadowatlasscale")->fval);
                    }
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
                    glUniform1i_(locations[COLLECT], collect && last);
                    glDispatchCompute_((width + 15)/16, (height + 15)/16, 1);
                    glMemoryBarrier_(last ? GL_TEXTURE_FETCH_BARRIER_BIT : GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                }
                if(cascademask) glBindSampler_(shadowunit, 0);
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
            presented = true;
            batches = 0;
            return true;
        }

        unsigned int reflectiontexture()
        {
            return presented ? result : 0;
        }

        const char *reflectionprofile()
        {
            if(mainmenu || !presented) return NULL;
            static string summary;
            const double kib = (double(width)*height*(bestdistance ? 12 : 8) + (statsbuffer ? sizeof(counts) : 0))/1024;
            if(sampled) formatstring(summary, "Reflections  %dx%d  %u batches  %u rays  %u hits  %u misses  %.1f KiB",
                                    width, height, presentedbatches, counts[0] + counts[1], counts[0], counts[1], kib);
            else formatstring(summary, "Reflections  %dx%d  %u batches  %.1f KiB  ray statistics %s", width, height, presentedbatches, kib,
                              bufferstorage && glMapBufferRange_ && fencesync && pollsync && deletesync ? "pending" : "unavailable");
            return summary;
        }

        void cleanupreflections()
        {
            releasetextures();
            for(auto &variants : programs) for(Program &program : variants)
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
