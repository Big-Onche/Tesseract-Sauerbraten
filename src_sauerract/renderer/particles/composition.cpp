#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        vec detail::particledepthscale()
        {
            if(!gdepthformat) return vec(eyematrix.d.z, eyematrix.c.w, eyematrix.d.w);
            return vec(-float(farplane), -farplane/255.0f, -farplane/(255.0f*255.0f));
        }

        void detail::uploadparticlescenedepth(GLuint program)
        {
            const vec scale = particledepthscale();
            glUniform1i_(glGetUniformLocation_(program, "particleDepthFormat"), gdepthformat);
            glUniform3f_(glGetUniformLocation_(program, "particleDepthScale"), scale.x, scale.y, scale.z);
            glUniform1f_(glGetUniformLocation_(program, "particleFar"), float(max(farplane, 1)));
        }

        void detail::reduceparticledepth(int width, int height)
        {
            ParticleTextureBinding scene = msaalight ?
                ParticleTextureBinding{ GL_TEXTURE6, GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_BINDING_2D_MULTISAMPLE, 0 } :
                ParticleTextureBinding{ GL_TEXTURE5, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 };
            scene.save();
            glBindTexture(scene.target, msaalight ? msdepthtex : gdepthtex);

            GLuint program = shaderprograms().depthreduceprogram;
            glUseProgram_(program);
            uploadparticlescenedepth(program);
            glUniform2i_(glGetUniformLocation_(program, "particleFullSize"), vieww, viewh);
            glUniform2i_(glGetUniformLocation_(program, "particleLowSize"), width, height);
            glUniform1i_(glGetUniformLocation_(program, "particleSceneSamples"), msaalight ? msaasamples : 0);
            glUniform4f_(glGetUniformLocation_(program, "particleDepthProjection"), projmatrix.c.z, projmatrix.d.z, projmatrix.c.w, projmatrix.d.w);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            scene.restore();
        }

        void detail::fillparticlefardepth(GLuint ranges)
        {
            ParticleTextureBinding depthrange = { GL_TEXTURE12, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 };
            depthrange.save();
            glBindTexture(depthrange.target, ranges);

            GLuint program = shaderprograms().fardepthprogram;
            glUseProgram_(program);
            glUniform4f_(glGetUniformLocation_(program, "particleDepthProjection"), projmatrix.c.z, projmatrix.d.z, projmatrix.c.w, projmatrix.d.w);
            glUniform1f_(glGetUniformLocation_(program, "particleThreshold"), gpuparticlesdepththreshold);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            depthrange.restore();
        }

        void detail::composeparticles(const ParticleTransparency &pass, const GLuint *textures, const GLuint *fartextures, GLuint ranges,
                                      GLuint scenedepth, const ParticleTransparency *destination, GLuint destinationdepth)
        {
            ParticleTextureBinding scene = msaalight ?
                ParticleTextureBinding{ GL_TEXTURE6, GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_BINDING_2D_MULTISAMPLE, 0 } :
                ParticleTextureBinding{ GL_TEXTURE5, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 };
            ParticleTextureBinding depthrange = { GL_TEXTURE12, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 };
            scene.save();
            glBindTexture(scene.target, scenedepth);
            depthrange.save();
            glBindTexture(depthrange.target, ranges);
            ParticleTextureBinding mergedepthex = { GL_TEXTURE13, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 };
            if(destination)
            {
                mergedepthex.save();
                glBindTexture(mergedepthex.target, destinationdepth);
            }

            ParticleTextureBinding rect[NUM_ATTACHMENTS], secondary[NUM_ATTACHMENTS];
            loopi(NUM_ATTACHMENTS)
            {
                rect[i] = { GLenum(GL_TEXTURE0 + i), GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 };
                rect[i].save();
                glBindTexture(rect[i].target, pass.multisample ? 0 : textures[i]);
                if(pass.reduced)
                {
                    secondary[i] = { GLenum(GL_TEXTURE7 + i), GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 };
                    secondary[i].save();
                    glBindTexture(secondary[i].target, fartextures ? fartextures[i] : 0);
                }
                else if(pass.multisample)
                {
                    secondary[i] = { GLenum(GL_TEXTURE7 + i), GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_BINDING_2D_MULTISAMPLE, 0 };
                    secondary[i].save();
                    glBindTexture(secondary[i].target, textures[i]);
                }
            }

            const int variant = (msaalight ? PARTICLE_COMPOSE_MS : 0) | (pass.reduced ? PARTICLE_COMPOSE_REDUCED : 0);
            const ShaderPrograms &programs = shaderprograms();
            GLuint program = destination ? programs.weightedmergeprogram[msaalight != 0] : programs.compositionprogram[variant];
            glUseProgram_(program);
            uploadparticlescenedepth(program);
            glUniform2i_(glGetUniformLocation_(program, "particleFullSize"), vieww, viewh);
            glUniform2i_(glGetUniformLocation_(program, "particleLowSize"), pass.width, pass.height);
            glUniform1i_(glGetUniformLocation_(program, "particleReduced"), pass.reduced);
            glUniform1i_(glGetUniformLocation_(program, "particleWeighted"), pass.mode == PARTICLE_WEIGHTED);
            glUniform1i_(glGetUniformLocation_(program, "particleHasEmission"), pass.emission);
            glUniform1i_(glGetUniformLocation_(program, "particleHasModulation"), pass.filter);
            glUniform1i_(glGetUniformLocation_(program, "particleHasFarLayer"), fartextures != NULL);
            glUniform1i_(glGetUniformLocation_(program, "particleQuality"), gpuparticlesdepthaware ? gpuparticlesupsamplingquality : 0);
            glUniform1i_(glGetUniformLocation_(program, "particleDebug"), gpuparticlesoitdebug);
            glUniform1f_(glGetUniformLocation_(program, "particleThreshold"), gpuparticlesdepththreshold);
            glUniform1f_(glGetUniformLocation_(program, "particleDebugScale"), max(ldrscale, 1e-6f));
            if(destination)
            {
                int layer = destination->reduced ? (destination->farDepth ? 2 : 1) : 0;
                glUniform2i_(glGetUniformLocation_(program, "particleDestinationSize"), destination->width, destination->height);
                glUniform1i_(glGetUniformLocation_(program, "particleDestinationLayer"), layer);
            }

            // The resolve, reconstruction and HDR blend share one draw and one GPU interval.
            ProfileGPU profile(PROFILE_COMPOSE);
            const bool reconstructing = pass.reduced && begintiming(RECONSTRUCTION_TIMING);
            const bool composing = begintiming(COMPOSITION_TIMING);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            endtiming(COMPOSITION_TIMING, composing);
            endtiming(RECONSTRUCTION_TIMING, reconstructing);

            if(!destination && lensFlares::particleCoverageActive())
            {
                const ivec4 &bounds = lensFlares::particleCoverageBounds();
                GLint scissor[4];
                bool scissored = glIsEnabled(GL_SCISSOR_TEST) != 0;
                if(scissored) glGetIntegerv(GL_SCISSOR_BOX, scissor);
                int left = scissored ? max(bounds.x, scissor[0]) : bounds.x;
                int bottom = scissored ? max(bounds.y, scissor[1]) : bounds.y;
                int right = scissored ? min(bounds.x + bounds.z, scissor[0] + scissor[2]) : bounds.x + bounds.z;
                int top = scissored ? min(bounds.y + bounds.w, scissor[1] + scissor[3]) : bounds.y + bounds.w;
                if(right > left && top > bottom)
                {
                    // The resolve alpha is the reconstructed opacity for both conventional and weighted particles.
                    glDrawBuffer(GL_COLOR_ATTACHMENT1);
                    glBlendFuncSeparatei_(0, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
                    glEnable(GL_SCISSOR_TEST);
                    glScissor(left, bottom, right - left, top - bottom);
                    glUniform1i_(glGetUniformLocation_(program, "particleDebug"), 0);
                    glDrawArrays(GL_TRIANGLES, 0, 3);
                    if(scissored) glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
                    else glDisable(GL_SCISSOR_TEST);
                    lensFlares::drawParticleCoverage(false);
                }
            }

            loopi(NUM_ATTACHMENTS)
            {
                rect[i].restore();
                if(pass.reduced || pass.multisample) secondary[i].restore();
            }
            if(destination) mergedepthex.restore();
            depthrange.restore();
            scene.restore();
        }
    }
}
