#include "../../engine/engine.h"
#include "internal.h"
#include "../profiler.h"
#include "../renderer.h"

extern int tqaa;

namespace renderer
{
    namespace raytracing
    {
        namespace
        {
            enum Uniform
            {
                CURRENT_WORLD_MATRIX, PREVIOUS_WORLD, PREVIOUS_PROJECTION, CAMERA, PIXEL_OFFSET, JITTER, PREVIOUS_JITTER, VIEWPORT,
                DEPTH_FORMAT, NEAR_PLANE, FAR_PLANE, ROUGH_SPEC, ROUGHNESS_SCALE, MOTION_VALID, DEBUG, AVATAR_ACTIVE, UNIFORM_COUNT
            };
            const char *const uniformnames[UNIFORM_COUNT] =
            {
                "rtWorldMatrix", "rtPreviousWorldMatrix", "rtPreviousProjection", "rtCamera", "rtPixelOffset", "rtJitter",
                "rtPreviousJitter", "rtViewport", "rtDepthFormat", "rtNearPlane", "rtFarPlane", "rtRoughSpec", "rtRoughnessScale",
                "rtMotionValid", "rtDebug", "rtAvatarActive"
            };
            struct Program
            {
                GLuint name;
                GLint uniforms[UNIFORM_COUNT];
                uint ticket;
                bool attempted;
            };
            struct History
            {
                GLuint specular, frames, surface;
            };
            struct Frame
            {
                matrix4 projection, world;
                vec camera, direction;
                const physent *view;
                vec2 jitter;
                int sampling, samples, depthformat, fardepth, antialias;
                float neardepth, roughnessscale, specularscale;
            };
            Program programs[2][2][2];
            struct TemporalHistory
            {
                History histories[2];
                Frame previous;
                GLuint debugtexture;
                int width, height, viewportwidth, viewportheight, index;
                bool valid;
            };
            TemporalHistory temporalhistories[REFLECTION_SURFACES];

            void releasetextures(TemporalHistory &state)
            {
                for(History &history : state.histories)
                {
                    if(!history.specular && !history.frames && !history.surface) continue;
                    const GLuint textures[] = { history.specular, history.frames, history.surface };
                    glDeleteTextures(3, textures);
                    history = {};
                }
                if(state.debugtexture) glDeleteTextures(1, &state.debugtexture);
                state.debugtexture = 0;
                state.width = state.height = state.viewportwidth = state.viewportheight = state.index = 0;
                state.valid = false;
            }

            bool poll(Program &program)
            {
                if(!pollcomputeprogram(program.ticket, program.name)) return false;
                program.attempted = true;
                if(!program.name) return false;
                loopi(UNIFORM_COUNT) program.uniforms[i] = glGetUniformLocation_(program.name, uniformnames[i]);
                return true;
            }

            bool load(Program &program, bool multisampled, bool debug, bool receiver)
            {
                if(program.attempted) return program.name != 0;
                if(program.ticket) return poll(program);
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/temporal.cfg")) return false;
                const char *source = getalias("rttemporalsource");
                if(!source || !*source) return false;
                const char *sources[] =
                {
                    "#version 430\n", multisampled ? "#define RT_REFLECTION_MSAA\n" : "",
                    debug ? "#define RT_TEMPORAL_DEBUG\n" : "", receiver ? "#define RT_REFLECTION_RECEIVER\n" : "", source
                };
                program.ticket = queuecomputeprogram(debug ? "Reflection temporal diagnostics" : "Reflection temporal accumulation",
                                                     sources, sizeof(sources)/sizeof(sources[0]));
                program.attempted = false;
                return poll(program);
            }

            void allocatetexture(GLuint &texture, GLenum format, GLenum channels, int w, int h, bool linear)
            {
                glGenTextures(1, &texture);
                if(!texture) return;
                glBindTexture(GL_TEXTURE_2D, texture);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
                if(linear)
                {
                    const GLfloat border[] = { 0.0f, 0.0f, 0.0f, 1.0f };
                    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
                }
                glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, channels, channels == GL_RG_INTEGER ? GL_UNSIGNED_INT : GL_FLOAT, NULL);
            }

            bool matches(const Frame &previous, const Frame &current)
            {
                return previous.sampling == current.sampling && previous.samples == current.samples && previous.depthformat == current.depthformat &&
                       previous.fardepth == current.fardepth && previous.neardepth == current.neardepth && previous.antialias == current.antialias &&
                       previous.roughnessscale == current.roughnessscale && previous.specularscale == current.specularscale &&
                       previous.view == current.view && previous.camera.dist(current.camera) <= 64.0f &&
                       previous.direction.dot(current.direction) > 0;
            }
        }

        VARFP(rtreflectiontemporal, 0, 1, 1,
        {
            if(!rtreflectiontemporal) resetreflectiontemporal();
            else invalidatereflectiontemporal();
        });

        void invalidatereflectiontemporal(ReflectionSurface surface)
        {
            if(surface == REFLECTION_SURFACES)
                for(TemporalHistory &history : temporalhistories) history.valid = false;
            else temporalhistories[surface].valid = false;
        }

        void resetreflectiontemporal(ReflectionSurface surface)
        {
            if(surface == REFLECTION_SURFACES)
                for(TemporalHistory &history : temporalhistories) releasetextures(history);
            else releasetextures(temporalhistories[surface]);
        }

        bool queuereflectiontemporal(ReflectionSurface surface, bool debug)
        {
            const bool receiver = surface != REFLECTION_OPAQUE, multisampled = msaasamples != 0;
            return rtreflectiontemporal && load(programs[receiver][multisampled][debug], multisampled, debug, receiver);
        }

        bool preparereflectiontemporal(ReflectionSurface surface, int w, int h, bool debug)
        {
            TemporalHistory &state = temporalhistories[surface];
            const bool receiver = surface != REFLECTION_OPAQUE;
            if(!queuereflectiontemporal(surface, debug))
            {
                invalidatereflectiontemporal(surface);
                return false;
            }
            if(state.width != w || state.height != h || state.viewportwidth != vieww || state.viewportheight != viewh) releasetextures(state);
            if(!debug && state.debugtexture)
            {
                glDeleteTextures(1, &state.debugtexture);
                state.debugtexture = 0;
            }
            if(state.histories[0].specular && (!debug || state.debugtexture)) return true;

            glActiveTexture_(GL_TEXTURE0);
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
            {
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
            if(!state.histories[0].specular)
            {
                for(History &history : state.histories)
                {
                    allocatetexture(history.specular, GL_RGBA16F, GL_RGBA, w, h, true);
                    allocatetexture(history.frames, GL_R16F, GL_RED, w, h, true);
                    allocatetexture(history.surface, GL_RG32UI, GL_RG_INTEGER, receiver ? w : vieww, receiver ? h : viewh, false);
                }
            }
            if(debug) allocatetexture(state.debugtexture, GL_RGBA16F, GL_RGBA, w, h, false);
            glBindTexture(GL_TEXTURE_2D, 0);
            const GLenum error = glGetError();
            if(error != GL_NO_ERROR || !state.histories[0].specular || !state.histories[0].frames || !state.histories[0].surface ||
               !state.histories[1].specular || !state.histories[1].frames || !state.histories[1].surface || (debug && !state.debugtexture))
            {
                if(error != GL_NO_ERROR && glerr) glerror(__FILE__, __LINE__, error);
                releasetextures(state);
                return false;
            }
            state.width = w;
            state.height = h;
            state.viewportwidth = vieww;
            state.viewportheight = viewh;
            return true;
        }

        unsigned int accumulatereflections(ReflectionSurface surface, unsigned int current, const matrix4 &projection, const vec2 &pixeloffset,
                                           int sampling, bool rough, int debug, bool timed, bool avatar)
        {
            TemporalHistory &state = temporalhistories[surface];
            const bool receiver = surface != REFLECTION_OPAQUE;
            // Cube's world matrix includes projection jitter. Offset its pixel input to recover Candela's unjittered coordinates.
            const vec2 jitter(0.5f * state.viewportwidth * (nojittermatrix.c.x - projmatrix.c.x),
                              0.5f * state.viewportheight * (nojittermatrix.c.y - projmatrix.c.y));
            const Frame frame = { projection, receiver ? linearworldmatrix : worldmatrix, camera1->o, camdir, camera1, jitter, sampling, msaasamples,
                                  gdepthformat, farplane, tqaa, nearplane, pbrroughnessscale, pbrspecularscale };
            const bool reuse = state.valid && matches(state.previous, frame);
            const Program &program = programs[receiver][msaasamples != 0][debug != 0];
            const GLint *locations = program.uniforms;
            const History &output = state.histories[state.index], &input = state.histories[state.index ^ 1];
            const GLuint textures[] = { current, reuse ? input.specular : 0, reuse ? input.frames : 0, reuse ? input.surface : 0 };
            profiling::Scope timer(profiling::RT_REFLECTION_TEMPORAL, timed);
            glUseProgram_(program.name);
            glUniformMatrix4fv_(locations[CURRENT_WORLD_MATRIX], 1, GL_FALSE, frame.world.a.v);
            if(reuse)
            {
                glUniformMatrix4fv_(locations[PREVIOUS_WORLD], 1, GL_FALSE, state.previous.world.a.v);
                glUniformMatrix4fv_(locations[PREVIOUS_PROJECTION], 1, GL_FALSE, state.previous.projection.a.v);
                glUniform2f_(locations[PREVIOUS_JITTER], state.previous.jitter.x, state.previous.jitter.y);
            }
            glUniform3fv_(locations[CAMERA], 1, frame.camera.v);
            glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
            glUniform2f_(locations[JITTER], jitter.x, jitter.y);
            glUniform2i_(locations[VIEWPORT], state.viewportwidth, state.viewportheight);
            glUniform1i_(locations[DEPTH_FORMAT], frame.depthformat);
            glUniform1f_(locations[NEAR_PLANE], frame.neardepth);
            glUniform1f_(locations[FAR_PLANE], float(frame.fardepth));
            glUniform1i_(locations[ROUGH_SPEC], rough);
            glUniform1f_(locations[ROUGHNESS_SCALE], frame.roughnessscale);
            glUniform1i_(locations[MOTION_VALID], reuse);
            glUniform1i_(locations[AVATAR_ACTIVE], avatar);
            if(debug) glUniform1i_(locations[DEBUG], debug);
            loopi(4)
            {
                glActiveTexture_(GL_TEXTURE0 + i);
                glBindSampler_(i, 0);
                glBindTexture(GL_TEXTURE_2D, textures[i]);
            }
            glBindImageTexture_(0, output.specular, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            glBindImageTexture_(1, output.frames, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R16F);
            glBindImageTexture_(2, output.surface, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RG32UI);
            if(debug) glBindImageTexture_(3, state.debugtexture, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            glDispatchCompute_((state.width + 15)/16, (state.height + 15)/16, 1);
            glMemoryBarrier_(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
            glBindImageTexture_(1, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R16F);
            glBindImageTexture_(2, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RG32UI);
            if(debug) glBindImageTexture_(3, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA16F);
            loopi(4)
            {
                glActiveTexture_(GL_TEXTURE0 + i);
                glBindTexture(GL_TEXTURE_2D, 0);
            }
            glActiveTexture_(GL_TEXTURE0);
            state.previous = frame;
            state.index ^= 1;
            state.valid = true;
            return debug ? state.debugtexture : output.specular;
        }

        unsigned long long reflectiontemporalbytes(ReflectionSurface surface)
        {
            const TemporalHistory &state = temporalhistories[surface];
            const unsigned long long pixels = static_cast<unsigned long long>(state.width) * state.height;
            const unsigned long long surfacepixels = surface == REFLECTION_OPAQUE ? 1ull * state.viewportwidth * state.viewportheight : pixels;
            return 2 * (10 * pixels + 8 * surfacepixels) + (state.debugtexture ? 8 * pixels : 0);
        }

        void cleanupreflectiontemporal()
        {
            resetreflectiontemporal();
            for(auto &receivers : programs) for(auto &multisampled : receivers) for(Program &program : multisampled)
            {
                cancelcomputeprogram(program.ticket);
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
        }
    }
}
