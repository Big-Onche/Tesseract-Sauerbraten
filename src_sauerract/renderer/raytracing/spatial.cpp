#include "../../engine/engine.h"
#include "internal.h"
#include "../profiler.h"
#include "../renderer.h"

namespace renderer
{
    namespace raytracing
    {
        namespace
        {
            enum SpatialPass { UPSCALE, UPSCALE_WEIGHTS, COMPOSITION_DEBUG, SPATIAL_PASSES };
            enum Uniform
            {
                VIEWPORT, DEPTH_FORMAT, CLIP_PLANES, LEGACY_SCALE, ROUGH_SPEC, WEIGHT_DEBUG,
                WORLD_MATRIX, CAMERA, PIXEL_OFFSET, LIGHT_SCALE, AVATAR_ACTIVE, AVATAR_WORLD, UNIFORM_COUNT
            };
            const char *const uniformnames[UNIFORM_COUNT] =
            {
                "rtViewport", "rtDepthFormat", "rtClipPlanes", "rtLegacyScale", "rtRoughSpec", "rtUpscaleDebug",
                "rtWorldMatrix", "rtCamera", "rtPixelOffset", "rtReflectionLightScale", "rtAvatarActive", "rtAvatarWorld"
            };
            struct Program
            {
                GLuint name;
                GLint uniforms[UNIFORM_COUNT];
                uint ticket;
                bool attempted;
            };
            struct Target
            {
                GLuint texture;
                int width, height;
            };
            Program programs[SPATIAL_PASSES][2];
            Target upscaled, compositiondebug;

            void release(Target &target)
            {
                if(target.texture) glDeleteTextures(1, &target.texture);
                target = {};
            }

            bool prepare(Target &target)
            {
                if(target.texture && target.width == vieww && target.height == viewh) return true;
                release(target);
                glGenTextures(1, &target.texture);
                if(!target.texture) return false;
                glActiveTexture_(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, target.texture);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, vieww, viewh, 0, GL_RGBA, GL_FLOAT, NULL);
                GLint width = 0, height = 0;
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
                glBindTexture(GL_TEXTURE_2D, 0);
                if(width != vieww || height != viewh)
                {
                    release(target);
                    return false;
                }
                target.width = width;
                target.height = height;
                return true;
            }

            bool poll(Program &program)
            {
                if(!pollcomputeprogram(program.ticket, program.name)) return false;
                program.attempted = true;
                if(!program.name) return false;
                loopi(UNIFORM_COUNT) program.uniforms[i] = glGetUniformLocation_(program.name, uniformnames[i]);
                return true;
            }

            bool load(Program &program, SpatialPass pass)
            {
                if(program.attempted) return program.name != 0;
                if(program.ticket) return poll(program);
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/upsample.cfg")) return false;
                const char *source = getalias("rtupsamplesource");
                if(!source || !*source) return false;
                const char *sources[] =
                {
                    "#version 430\n",
                    msaasamples ? "#define RT_REFLECTION_MSAA\n" : "",
                    pass == UPSCALE_WEIGHTS ? "#define RT_REFLECTION_WEIGHT_DEBUG\n" :
                    pass == COMPOSITION_DEBUG ? "#define RT_REFLECTION_COMPOSITION_DEBUG\n" : "",
                    source
                };
                const char *const names[] =
                {
                    "Reflection spatial upscaling", "Reflection spatial weight diagnostics", "Reflection composition diagnostics"
                };
                program.ticket = queuecomputeprogram(names[pass], sources, sizeof(sources)/sizeof(sources[0]));
                program.attempted = false;
                return poll(program);
            }

            GLuint dispatch(SpatialPass pass, Target &target, GLuint input, bool rough, int weight, const vec2 &pixeloffset, bool timed,
                            const matrix4 *avatarworld)
            {
                Program &program = programs[pass][msaasamples != 0];
                if(!load(program, pass) || !prepare(target)) return 0;
                const GLint *locations = program.uniforms;
                glUseProgram_(program.name);
                glUniform2i_(locations[VIEWPORT], vieww, viewh);
                glUniform1i_(locations[DEPTH_FORMAT], gdepthformat);
                glUniform2f_(locations[LEGACY_SCALE], pbrroughnessscale, pbrspecularscale);
                glUniform1i_(locations[AVATAR_ACTIVE], avatarworld != nullptr);
                if(avatarworld) glUniformMatrix4fv_(locations[AVATAR_WORLD], 1, GL_FALSE, avatarworld->a.v);
                if(pass == COMPOSITION_DEBUG)
                {
                    glUniformMatrix4fv_(locations[WORLD_MATRIX], 1, GL_FALSE, worldmatrix.a.v);
                    glUniform3fv_(locations[CAMERA], 1, camera1->o.v);
                    glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
                    glUniform1f_(locations[LIGHT_SCALE], 255.0f * (2.0f * ldrscaleb));
                }
                else
                {
                    glUniform2f_(locations[CLIP_PLANES], nearplane, float(farplane));
                    glUniform1i_(locations[ROUGH_SPEC], rough);
                    if(pass == UPSCALE_WEIGHTS) glUniform1i_(locations[WEIGHT_DEBUG], weight);
                }
                // The caller already bound the opaque depth, normal and color at units 16-18.
                glActiveTexture_(GL_TEXTURE0);
                glBindSampler_(0, 0);
                glBindTexture(GL_TEXTURE_2D, input);
                glBindImageTexture_(0, target.texture, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
                {
                    profiling::Scope timer(profiling::RT_REFLECTION_UPSCALE, timed);
                    glMemoryBarrier_(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                    glDispatchCompute_((vieww + 15)/16, (viewh + 15)/16, 1);
                    glMemoryBarrier_(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                }
                glBindTexture(GL_TEXTURE_2D, 0);
                return target.texture;
            }
        }

        unsigned int upscalereflections(unsigned int input, bool rough, int weight, bool timed, const matrix4 *avatarworld)
        {
            return dispatch(weight < 0 ? UPSCALE : UPSCALE_WEIGHTS, upscaled, input, rough, weight, vec2(0, 0), timed, avatarworld);
        }

        unsigned int debugreflectioncomposition(unsigned int input, const vec2 &pixeloffset, const matrix4 *avatarworld)
        {
            return dispatch(COMPOSITION_DEBUG, compositiondebug, input, false, 0, pixeloffset, false, avatarworld);
        }

        unsigned long long reflectionupscalebytes()
        {
            return 8ull * upscaled.width * upscaled.height;
        }

        void resetreflectionupscale()
        {
            release(upscaled);
        }

        void resetreflectioncompositiondebug()
        {
            release(compositiondebug);
        }

        void cleanupreflectionspatial()
        {
            resetreflectionupscale();
            resetreflectioncompositiondebug();
            for(auto &variants : programs) for(Program &program : variants)
            {
                cancelcomputeprogram(program.ticket);
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
        }
    }
}
