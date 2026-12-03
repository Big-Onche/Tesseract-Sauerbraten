#include "../../engine/engine.h"
#include "particles.h"

extern int softparticles;

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        bool detail::distortionenabled()
        {
            return gpuparticlesdistortion && gpuparticlesdistortionquality && gpuparticlesdistortionstrength > 0 &&
                gpuparticlesdistortionmaxoffset > 0;
        }

        bool detail::distortionbatch(int batch, const Definitions &definitions)
        {
            const int material = batchmaterial(batch, definitions);
            if(material < 0 || !particledrawable(batch)) return false;
            const MaterialDefinition &entry = definitions.materials[material];
            return entry.gpu.distortion && entry.gpu.distortionmode != DISTORT_NONE && entry.gpu.distortionstrength > 0 &&
                entry.tex && entry.tex->id;
        }

        struct DistortionOwner
        {
            physent *owner;
            uint32_t token;
            int64_t until;
        };
        static DistortionOwner owners[MAX_DISTORTION_OWNERS] = {};
        static uint32_t ownergeneration = 0;

        uint32_t detail::trackdistortionowner(physent *owner, int fade)
        {
            const int64_t until = int64_t(lastmillis) + max(fade, 1) + 32;
            int slot = -1;
            loopi(MAX_DISTORTION_OWNERS)
            {
                DistortionOwner &entry = owners[i];
                if(entry.owner == owner && entry.until > lastmillis)
                {
                    entry.until = max(entry.until, until);
                    return entry.token;
                }
                if(slot < 0 && (!entry.owner || entry.until <= lastmillis)) slot = i;
            }
            if(slot < 0) return 0;
            ownergeneration = ownergeneration % 262143 + 1;
            uint32_t token = ownergeneration*MAX_DISTORTION_OWNERS + slot;
            owners[slot] = { owner, token, until };
            return token;
        }

        void removedistortionowner(physent *owner)
        {
            for(DistortionOwner &entry : owners) if(!owner || entry.owner == owner) entry = {};
        }

        static void uploadowners(GLuint program)
        {
            vec4 transforms[MAX_DISTORTION_OWNERS];
            loopi(MAX_DISTORTION_OWNERS)
            {
                const DistortionOwner &entry = owners[i];
                transforms[i] = vec4(0, 0, 0, 0);
                if(!entry.owner || entry.until <= lastmillis) continue;
                // Equal endpoints fetch the muzzle without tracing a segment. A
                // disabled attachment leaves the particle at its emission point.
                const vec sentinel(-1e10f, -1e10f, -1e10f);
                vec position = sentinel, endpoint = sentinel;
                game::particletrack(entry.owner, position, endpoint);
                transforms[i] = vec4(position, position.x == sentinel.x ? -float(entry.token) : float(entry.token));
            }
            glUniform4fv_(glGetUniformLocation_(program, "particleDistortionOwners[0]"), MAX_DISTORTION_OWNERS, transforms[0].v);
        }

        struct DistortionTargets
        {
            GLuint accum, fields[2], reconstruction, reconstructed, snapshot, scene, reduction, ranges;
            int width, height, fullwidth, fullheight, layers, samples;
            GLenum sceneformat, reconstructionformat;
            bool failed;
        };
        static DistortionTargets targets = {};
        static int candidatebatches = 0;

        void detail::cleanupdistortion()
        {
            if(targets.accum || targets.reconstruction || targets.snapshot || targets.reduction)
            {
                const GLuint fbos[] = { targets.accum, targets.reconstruction, targets.snapshot, targets.reduction };
                const GLuint textures[] = { targets.fields[0], targets.fields[1], targets.reconstructed, targets.scene, targets.ranges };
                glDeleteFramebuffers_(sizeof(fbos)/sizeof(fbos[0]), fbos);
                glDeleteTextures(sizeof(textures)/sizeof(textures[0]), textures);
            }
            targets = {};
            candidatebatches = 0;
        }

        struct DistortionState
        {
            GLint draw, read, viewport[4], vao, indirect, active, depthfunc;
            GLboolean depthwrite;
            bool depth, stencil, scissor, cull, alphacoverage;
            struct BlendState
            {
                GLint src, dst, srcalpha, dstalpha, eq, eqalpha;
                GLboolean enabled, mask[4];
            } blend[2];
            ParticleTextureBinding textures[11] =
            {
                { GL_TEXTURE0, GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_BINDING_2D_MULTISAMPLE, 0 },
                { GL_TEXTURE0, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 },
                { GL_TEXTURE0, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 },
                { GL_TEXTURE1, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 },
                { GL_TEXTURE1, GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_BINDING_2D_MULTISAMPLE, 0 },
                { GL_TEXTURE4, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 },
                { GL_TEXTURE5, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 },
                { GL_TEXTURE6, GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_BINDING_2D_MULTISAMPLE, 0 },
                { GL_TEXTURE10, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 },
                { GL_TEXTURE11, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 },
                { GL_TEXTURE12, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 }
            };

            DistortionState()
            {
                glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
                glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
                glGetIntegerv(GL_VIEWPORT, viewport);
                glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
                glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &indirect);
                glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
                glGetIntegerv(GL_DEPTH_FUNC, &depthfunc);
                glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
                depth = glIsEnabled(GL_DEPTH_TEST);
                stencil = glIsEnabled(GL_STENCIL_TEST);
                scissor = glIsEnabled(GL_SCISSOR_TEST);
                cull = glIsEnabled(GL_CULL_FACE);
                alphacoverage = glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE);
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_STENCIL_TEST);
                glDisable(GL_SCISSOR_TEST);
                glDisable(GL_CULL_FACE);
                glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
                glDepthMask(GL_FALSE);
                loopi(2)
                {
                    BlendState &b = blend[i];
                    b.enabled = glIsEnabledi_(GL_BLEND, i);
                    glGetIntegeri_v_(GL_BLEND_SRC_RGB, i, &b.src);
                    glGetIntegeri_v_(GL_BLEND_DST_RGB, i, &b.dst);
                    glGetIntegeri_v_(GL_BLEND_SRC_ALPHA, i, &b.srcalpha);
                    glGetIntegeri_v_(GL_BLEND_DST_ALPHA, i, &b.dstalpha);
                    glGetIntegeri_v_(GL_BLEND_EQUATION_RGB, i, &b.eq);
                    glGetIntegeri_v_(GL_BLEND_EQUATION_ALPHA, i, &b.eqalpha);
                    glGetBooleani_v_(GL_COLOR_WRITEMASK, i, b.mask);
                    glColorMaski_(i, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glDisablei_(GL_BLEND, i);
                }
                for(ParticleTextureBinding &texture : textures) texture.save();
                glBindVertexArray_(particlevao());
                glActiveTexture_(GL_TEXTURE0);
            }

            ~DistortionState()
            {
                loopi(2)
                {
                    BlendState &b = blend[i];
                    if(b.enabled) glEnablei_(GL_BLEND, i);
                    glBlendFuncSeparatei_(i, b.src, b.dst, b.srcalpha, b.dstalpha);
                    glBlendEquationSeparatei_(i, b.eq, b.eqalpha);
                    glColorMaski_(i, b.mask[0], b.mask[1], b.mask[2], b.mask[3]);
                }
                if(depth) glEnable(GL_DEPTH_TEST);
                if(stencil) glEnable(GL_STENCIL_TEST);
                if(scissor) glEnable(GL_SCISSOR_TEST);
                if(cull) glEnable(GL_CULL_FACE);
                if(alphacoverage) glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
                glDepthFunc(depthfunc);
                glDepthMask(depthwrite);
                for(const ParticleTextureBinding &texture : textures) texture.restore();
                glActiveTexture_(active);
                glBindVertexArray_(vao);
                glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, indirect);
                glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, draw);
                glBindFramebuffer_(GL_READ_FRAMEBUFFER, read);
            }
        };

        static void bindtexture(GLenum unit, GLenum target, GLuint texture)
        {
            glActiveTexture_(unit);
            glBindTexture(target, texture);
        }

        static void colortarget(GLuint &texture, GLenum attachment, GLenum format, int width, int height, int samples = 0)
        {
            GLenum type = samples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            glGenTextures(1, &texture);
            if(samples)
            {
                glBindTexture(type, texture);
                glTexImage2DMultisample_(type, samples, format, width, height, GL_TRUE);
            }
            else createtexture(texture, width, height, NULL, 3, 0, format, type);
            glFramebufferTexture2D_(GL_FRAMEBUFFER, attachment, type, texture, 0);
        }

        static void bindnewtarget(GLuint &fbo)
        {
            glGenFramebuffers_(1, &fbo);
            glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
        }

        static bool allocate(int width, int height, int layers, int samples, bool snapshot)
        {
            if(targets.width != width || targets.height != height || targets.fullwidth != vieww || targets.fullheight != viewh ||
               targets.layers != layers || targets.samples != samples || targets.sceneformat != hdrformat)
            {
                cleanupdistortion();
                targets.width = width;
                targets.height = height;
                targets.fullwidth = vieww;
                targets.fullheight = viewh;
                targets.layers = layers;
                targets.samples = samples;
                targets.sceneformat = hdrformat;
            }
            if(targets.failed) return false;
            const GLenum reconstructionformat = gpuparticlesdistortiondebug ? GL_RGBA16F : GL_RG16F;
            if(targets.accum && targets.reconstructionformat == reconstructionformat && (!snapshot || targets.snapshot)) return true;
            bool complete = true;
            clearerrors();
            if(!targets.accum)
            {
                bindnewtarget(targets.accum);
                const GLenum attachments[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
                loopi(layers) colortarget(targets.fields[i], attachments[i], GL_RGBA16F, width, height);
                glDrawBuffers_(layers, attachments);
                complete = glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            }
            if(targets.reconstructionformat != reconstructionformat)
            {
                if(!targets.reconstruction) bindnewtarget(targets.reconstruction);
                else
                {
                    glBindFramebuffer_(GL_FRAMEBUFFER, targets.reconstruction);
                    glDeleteTextures(1, &targets.reconstructed);
                }
                colortarget(targets.reconstructed, GL_COLOR_ATTACHMENT0, reconstructionformat, vieww, viewh);
                targets.reconstructionformat = reconstructionformat;
                complete &= glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            }
            if(snapshot && !targets.snapshot)
            {
                bindnewtarget(targets.snapshot);
                colortarget(targets.scene, GL_COLOR_ATTACHMENT0, hdrformat, vieww, viewh, samples);
                complete &= glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            }
            if(checkerror("Allocating particle distortion targets") && complete) return true;
            targets.failed = true;
            conoutf(CON_WARN, "[GPU Particles] Distortion framebuffer unavailable");
            return false;
        }

        static GLuint distortiondepth(int width, int height)
        {
            if(width == vieww && height == viewh && !msaalight) return 0;
            glViewport(0, 0, width, height);
            GLuint ranges = sharedparticledepthranges(width, height);
            if(!ranges)
            {
                if(!targets.reduction)
                {
                    glActiveTexture_(GL_TEXTURE0);
                    bindnewtarget(targets.reduction);
                    colortarget(targets.ranges, GL_COLOR_ATTACHMENT0, GL_RG32F, width, height);
                    if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    {
                        targets.failed = true;
                        conoutf(CON_WARN, "[GPU Particles] Distortion depth ranges unavailable");
                        return 0;
                    }
                }
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, targets.reduction);
                reduceparticledepth(width, height);
                ranges = targets.ranges;
            }
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            return ranges;
        }

        static void uploadview(GLuint program)
        {
            glUniform2i_(glGetUniformLocation_(program, "particleFullSize"), vieww, viewh);
            glUniform1i_(glGetUniformLocation_(program, "particleDistortionQuality"), gpuparticlesdistortionquality);
            glUniform1i_(glGetUniformLocation_(program, "particleDebug"), gpuparticlesdistortiondebug);
            glUniform1f_(glGetUniformLocation_(program, "particleMaxOffset"), gpuparticlesdistortionmaxoffset);
        }

        static void accumulatedistortion(const int *batches, int count, GLuint depthranges)
        {
            const GLuint program = shaderprograms().distortiondraw;
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, targets.accum);
            glViewport(0, 0, targets.width, targets.height);
            const GLfloat zero[] = { 0, 0, 0, 0 };
            loopi(targets.layers)
            {
                glClearBufferfv_(GL_COLOR, i, zero);
                glEnablei_(GL_BLEND, i);
                glBlendFuncSeparatei_(i, GL_ONE, GL_ONE, GL_ONE, GL_ONE);
                glBlendEquationSeparatei_(i, GL_FUNC_ADD, GL_FUNC_ADD);
            }

            glUseProgram_(program);
            if(profileisolationactive) uploadprofileisolation(program, shaderprograms().distortionisolation);
            const vec2 projection = projmatrix.lineardepthscale();
            glUniformMatrix4fv_(glGetUniformLocation_(program, "particleViewProjection"), 1, GL_FALSE, camprojmatrix.a.v);
            glUniform3f_(glGetUniformLocation_(program, "particleRight"), camright.x, camright.y, camright.z);
            glUniform3f_(glGetUniformLocation_(program, "particleUp"), camup.x, camup.y, camup.z);
            glUniform3f_(glGetUniformLocation_(program, "particleCamera"), camera1->o.x, camera1->o.y, camera1->o.z);
            glUniform2f_(glGetUniformLocation_(program, "depthProjection"), projection.x, projection.y);
            glUniform1i_(glGetUniformLocation_(program, "particleSoft"), softparticles);
            glUniform1i_(glGetUniformLocation_(program, "particleUseReducedDepth"), depthranges != 0);
            glUniform1i_(glGetUniformLocation_(program, "particleDistortionQuality"), gpuparticlesdistortionquality);
            uploadparticlescenedepth(program);
            uploadowners(program);
            DeformationBinding deformation(true, true);
            glUniform1i_(glGetUniformLocation_(program, "particleNoiseAvailable"), deformation.available);
            deformation.upload(glGetUniformLocation_(program, "particleDeformationSettings"));
            glUniform3f_(glGetUniformLocation_(program, "particleDeformationWind"), gpuparticlewindx*gpuparticlewindstrength,
                         gpuparticlewindy*gpuparticlewindstrength, gpuparticlewindz*gpuparticlewindstrength);

            const Definitions &definitions = currentdefinitions();
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, buffernames()[DRAW]);
            bindbuffer(POOL_BINDING, POOL);
            bindbuffer(DEST_BINDING, SORTED);
            bindbuffer(DEAD_BINDING, DRAW);
            bindbuffer(MATERIAL_BINDING, MATERIALS);
            bindbuffer(EMITTER_BINDING, EMITTERS);
            const GLint batchlocation = glGetUniformLocation_(program, "particleBatch");
            ProfileDraws draws;
            loopi(count)
            {
                const int batch = batches[i];
                const int material = batchmaterial(batch, definitions);
                const MaterialDefinition &entry = definitions.materials[material];
                bindtexture(GL_TEXTURE0, GL_TEXTURE_2D, entry.tex->id);
                if(entry.distortiontex) bindtexture(GL_TEXTURE4, GL_TEXTURE_2D, entry.distortiontex->id);
                if(entry.thicknesstex) bindtexture(GL_TEXTURE10, GL_TEXTURE_2D, entry.thicknesstex->id);
                if(entry.normaltex) bindtexture(GL_TEXTURE11, GL_TEXTURE_2D, entry.normaltex->id);
                glUniform1i_(batchlocation, batch);
                if(profilecollecting) draws.draw(PROFILE_DISTORT_DRAW, material);
                glDrawArraysIndirect_(GL_TRIANGLES, reinterpret_cast<const void *>(size_t(batch)*sizeof(DrawCommand)));
                if(profilecollecting) draws.submitted();
            }
            draws.close();
            loopi(targets.layers) glDisablei_(GL_BLEND, i);
        }

        void renderdistortion()
        {
            candidatebatches = 0;
            if(drawtex || !initialized() || !hassubmission() || !distortionenabled() || vieww <= 0 || viewh <= 0 ||
               !glDrawBuffers_ || !glClearBufferfv_ || !glColorMaski_ || !glGetBooleani_v_ || !glIsEnabledi_ || !glBlitFramebuffer_) return;
            const bool reduced = gpuparticlesrenderscale < 1;
            const int samples = msaalight ? msaasamples : 0;
            const ShaderPrograms &programs = shaderprograms();
            const GLuint resolve = programs.distortionresolve[samples != 0];
            if(!programs.distortiondraw || !programs.distortionreconstruct || !resolve || ((reduced || samples) && !programs.depthreduceprogram) ||
               (samples && !glTexImage2DMultisample_)) return;

            const Definitions &definitions = currentdefinitions();
            int batches[END_BATCHES], count = 0;
            loopi(END_BATCHES) if(distortionbatch(i, definitions) &&
                (!profileisolationactive || profilevisiblematerial(batchmaterial(i, definitions)))) batches[count++] = i;
            if(!count && !gpuparticlesdistortiondebug) return;

            GLint framebuffer = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
            if(GLuint(framebuffer) != (samples ? mshdrfbo : hdrfbo)) return;
            const int width = max(1, int(ceilf(vieww*gpuparticlesrenderscale))), height = max(1, int(ceilf(viewh*gpuparticlesrenderscale)));
            const int layers = gpuparticlesdistortionquality >= 2 ? 2 : 1;
            ProfileCPUTime cpu(CPU_RENDER);
            ProgramBindings bindings(NUM_BINDINGS);
            DistortionState state;
            if(!allocate(width, height, layers, samples, !gpuparticlesdistortiondebug)) return;
            candidatebatches = count;

            {
                ProfileGPU profile(PROFILE_DISTORT_ACCUM);
                bool timed = begintiming(DISTORTION_ACCUM_TIMING);
                GLuint ranges = 0;
                {
                    ProfileGPU depth(PROFILE_DEPTH, -1, reduced || samples);
                    ranges = distortiondepth(width, height);
                }
                if(!ranges && (width != vieww || height != viewh || samples))
                {
                    endtiming(DISTORTION_ACCUM_TIMING, timed);
                    return;
                }
                if(samples) bindtexture(GL_TEXTURE6, GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
                else bindtexture(GL_TEXTURE5, GL_TEXTURE_RECTANGLE, gdepthtex);
                bindtexture(GL_TEXTURE12, GL_TEXTURE_RECTANGLE, ranges);
                accumulatedistortion(batches, count, ranges);
                endtiming(DISTORTION_ACCUM_TIMING, timed);
            }

            {
                ProfileGPU profile(PROFILE_DISTORT_RECONSTRUCT);
                const bool timed = begintiming(DISTORTION_RECONSTRUCTION_TIMING);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, targets.reconstruction);
                glViewport(0, 0, vieww, viewh);
                bindtexture(GL_TEXTURE0, GL_TEXTURE_RECTANGLE, targets.fields[0]);
                bindtexture(GL_TEXTURE1, GL_TEXTURE_RECTANGLE, targets.fields[1]);
                const GLuint reconstruct = programs.distortionreconstruct;
                glUseProgram_(reconstruct);
                uploadview(reconstruct);
                uploadparticlescenedepth(reconstruct);
                glUniform2i_(glGetUniformLocation_(reconstruct, "particleLowSize"), width, height);
                glUniform1i_(glGetUniformLocation_(reconstruct, "particleSceneSamples"), samples);
                glUniform1i_(glGetUniformLocation_(reconstruct, "particleDistortionDepthAware"), gpuparticlesdistortiondepthaware);
                glUniform1f_(glGetUniformLocation_(reconstruct, "particleDistortionStrength"), gpuparticlesdistortionstrength);
                glUniform1f_(glGetUniformLocation_(reconstruct, "particleThreshold"), gpuparticlesdepththreshold);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                endtiming(DISTORTION_RECONSTRUCTION_TIMING, timed);
            }

            ProfileGPU profile(PROFILE_DISTORT_RESOLVE);
            const bool timed = begintiming(DISTORTION_RESOLVE_TIMING);
            if(!gpuparticlesdistortiondebug)
            {
                glBindFramebuffer_(GL_READ_FRAMEBUFFER, framebuffer);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, targets.snapshot);
                glBlitFramebuffer_(0, 0, vieww, viewh, 0, 0, vieww, viewh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            }
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer);
            bindtexture(GL_TEXTURE0, GL_TEXTURE_RECTANGLE, targets.reconstructed);
            bindtexture(GL_TEXTURE1, samples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE, targets.scene);
            glUseProgram_(resolve);
            uploadview(resolve);
            glUniform1f_(glGetUniformLocation_(resolve, "particleDebugScale"), ldrscale);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            endtiming(DISTORTION_RESOLVE_TIMING, timed);
        }

        size_t detail::distortionbytes()
        {
            const size_t low = size_t(targets.width)*targets.height, full = size_t(targets.fullwidth)*targets.fullheight;
            const int sceneBytes = targets.sceneformat == GL_RGB16F ? 6 : 4;
            return low*((targets.accum ? targets.layers*8 : 0) + (targets.ranges ? 8 : 0)) +
                full*((targets.reconstructed ? (targets.reconstructionformat == GL_RGBA16F ? 8 : 4) : 0) +
                      (targets.scene ? sceneBytes*max(targets.samples, 1) : 0));
        }

        void detail::reportdistortion()
        {
            conoutf(CON_INIT, "[GPU Particles] Distortion quality %d, %d x %d, %d layers, %d candidate batches, ~%.2f MiB",
                    gpuparticlesdistortionquality, targets.width, targets.height, targets.layers, candidatebatches, distortionbytes()/(1024.0*1024.0));
        }
    }
}
