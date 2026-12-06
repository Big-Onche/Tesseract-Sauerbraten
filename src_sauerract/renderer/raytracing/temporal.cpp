#include "../../engine/engine.h"
#include "raytracing.h"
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
                DEPTH_FORMAT, NEAR_PLANE, FAR_PLANE, ROUGH_SPEC, ROUGHNESS_SCALE, MOTION_VALID, DEBUG, UNIFORM_COUNT
            };
            const char *const uniformnames[UNIFORM_COUNT] =
            {
                "rtWorldMatrix", "rtPreviousWorldMatrix", "rtPreviousProjection", "rtCamera", "rtPixelOffset", "rtJitter",
                "rtPreviousJitter", "rtViewport", "rtDepthFormat", "rtNearPlane", "rtFarPlane", "rtRoughSpec", "rtRoughnessScale",
                "rtMotionValid", "rtDebug"
            };
            struct Program
            {
                GLuint name;
                GLint uniforms[UNIFORM_COUNT];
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
            Program programs[2][2];
            History histories[2];
            Frame previous;
            GLuint debugtexture;
            int width, height, viewportwidth, viewportheight, index;
            bool valid;

            void releasetextures()
            {
                for(History &history : histories)
                {
                    if(!history.specular && !history.frames && !history.surface) continue;
                    const GLuint textures[] = { history.specular, history.frames, history.surface };
                    glDeleteTextures(3, textures);
                    history = {};
                }
                if(debugtexture) glDeleteTextures(1, &debugtexture);
                debugtexture = 0;
                width = height = viewportwidth = viewportheight = index = 0;
                valid = false;
            }

            bool load(Program &program, bool multisampled, bool debug)
            {
                if(program.attempted) return program.name != 0;
                program.attempted = true;
                if(!execfile("sauerract/config/glsl/raytracing/temporal.cfg")) return false;
                const char *source = getalias("rttemporalsource");
                if(!source || !*source) return false;
                const char *sources[] =
                {
                    "#version 430\n", multisampled ? "#define RT_REFLECTION_MSAA\n" : "",
                    debug ? "#define RT_TEMPORAL_DEBUG\n" : "", source
                };
                program.name = compilecomputeprogram(debug ? "Reflection temporal diagnostics" : "Reflection temporal accumulation",
                                                     sources, sizeof(sources)/sizeof(sources[0]));
                if(!program.name) return false;
                loopi(UNIFORM_COUNT) program.uniforms[i] = glGetUniformLocation_(program.name, uniformnames[i]);
                return true;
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

            bool matches(const Frame &current)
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
            if(!rtreflectiontemporal) releasetextures();
            else invalidatereflectiontemporal();
        });

        void invalidatereflectiontemporal()
        {
            valid = false;
        }

        void resetreflectiontemporal()
        {
            releasetextures();
        }

        bool preparereflectiontemporal(int w, int h, bool debug)
        {
            if(!rtreflectiontemporal || !load(programs[msaasamples != 0][debug], msaasamples != 0, debug))
            {
                invalidatereflectiontemporal();
                return false;
            }
            if(width != w || height != h || viewportwidth != vieww || viewportheight != viewh) releasetextures();
            if(!debug && debugtexture)
            {
                glDeleteTextures(1, &debugtexture);
                debugtexture = 0;
            }
            if(histories[0].specular && (!debug || debugtexture)) return true;

            glActiveTexture_(GL_TEXTURE0);
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
            {
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
            if(!histories[0].specular)
            {
                for(History &history : histories)
                {
                    allocatetexture(history.specular, GL_RGBA16F, GL_RGBA, w, h, true);
                    allocatetexture(history.frames, GL_R16F, GL_RED, w, h, true);
                    allocatetexture(history.surface, GL_RG32UI, GL_RG_INTEGER, vieww, viewh, false);
                }
            }
            if(debug) allocatetexture(debugtexture, GL_RGBA16F, GL_RGBA, w, h, false);
            glBindTexture(GL_TEXTURE_2D, 0);
            const GLenum error = glGetError();
            if(error != GL_NO_ERROR || !histories[0].specular || !histories[0].frames || !histories[0].surface ||
               !histories[1].specular || !histories[1].frames || !histories[1].surface || (debug && !debugtexture))
            {
                if(error != GL_NO_ERROR && glerr) glerror(__FILE__, __LINE__, error);
                releasetextures();
                return false;
            }
            width = w;
            height = h;
            viewportwidth = vieww;
            viewportheight = viewh;
            return true;
        }

        unsigned int accumulatereflections(unsigned int current, const matrix4 &projection, const vec2 &pixeloffset,
                                           int sampling, bool rough, int debug, bool timed)
        {
            // Cube's world matrix includes projection jitter. Offset its pixel input to recover Candela's unjittered coordinates.
            const vec2 jitter(0.5f * viewportwidth * (nojittermatrix.c.x - projmatrix.c.x),
                              0.5f * viewportheight * (nojittermatrix.c.y - projmatrix.c.y));
            const Frame frame = { projection, worldmatrix, camera1->o, camdir, camera1, jitter, sampling, msaasamples, gdepthformat, farplane, tqaa,
                                  nearplane, pbrroughnessscale, pbrspecularscale };
            const bool reuse = valid && matches(frame);
            const Program &program = programs[msaasamples != 0][debug != 0];
            const GLint *locations = program.uniforms;
            const History &output = histories[index], &input = histories[index ^ 1];
            const GLuint textures[] = { current, reuse ? input.specular : 0, reuse ? input.frames : 0, reuse ? input.surface : 0 };
            profiling::Scope timer(profiling::RT_REFLECTION_TEMPORAL, timed);
            glUseProgram_(program.name);
            glUniformMatrix4fv_(locations[CURRENT_WORLD_MATRIX], 1, GL_FALSE, frame.world.a.v);
            if(reuse)
            {
                glUniformMatrix4fv_(locations[PREVIOUS_WORLD], 1, GL_FALSE, previous.world.a.v);
                glUniformMatrix4fv_(locations[PREVIOUS_PROJECTION], 1, GL_FALSE, previous.projection.a.v);
                glUniform2f_(locations[PREVIOUS_JITTER], previous.jitter.x, previous.jitter.y);
            }
            glUniform3fv_(locations[CAMERA], 1, frame.camera.v);
            glUniform2f_(locations[PIXEL_OFFSET], pixeloffset.x, pixeloffset.y);
            glUniform2f_(locations[JITTER], jitter.x, jitter.y);
            glUniform2i_(locations[VIEWPORT], viewportwidth, viewportheight);
            glUniform1i_(locations[DEPTH_FORMAT], frame.depthformat);
            glUniform1f_(locations[NEAR_PLANE], frame.neardepth);
            glUniform1f_(locations[FAR_PLANE], float(frame.fardepth));
            glUniform1i_(locations[ROUGH_SPEC], rough);
            glUniform1f_(locations[ROUGHNESS_SCALE], frame.roughnessscale);
            glUniform1i_(locations[MOTION_VALID], reuse);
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
            if(debug) glBindImageTexture_(3, debugtexture, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            glDispatchCompute_((width + 15)/16, (height + 15)/16, 1);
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
            previous = frame;
            index ^= 1;
            valid = true;
            return debug ? debugtexture : output.specular;
        }

        unsigned long long reflectiontemporalbytes()
        {
            const unsigned long long pixels = static_cast<unsigned long long>(width) * height;
            return 2 * (10 * pixels + 8ull * viewportwidth * viewportheight) + (debugtexture ? 8 * pixels : 0);
        }

        void cleanupreflectiontemporal()
        {
            releasetextures();
            for(auto &multisampled : programs) for(Program &program : multisampled)
            {
                if(program.name) glDeleteProgram_(program.name);
                program = {};
            }
        }
    }
}
