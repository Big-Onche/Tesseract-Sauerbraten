#include "../../engine/engine.h"
#include "particles.h"

extern float particlebright;
extern int softparticles;

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static GLuint vao = 0;
        static GLuint deformationnoise = 0;

        bool detail::createvao()
        {
            glGenVertexArrays_(1, &vao);
            return checkerror("Creating the billboard VAO") && vao;
        }

        void detail::releasevao()
        {
            if(vao) glDeleteVertexArrays_(1, &vao);
            vao = 0;
        }

        GLuint detail::particlevao()
        {
            return vao;
        }

        void detail::ParticleTextureBinding::save()
        {
            glActiveTexture_(unit);
            glGetIntegerv(binding, &previous);
        }

        void detail::ParticleTextureBinding::restore() const
        {
            glActiveTexture_(unit);
            glBindTexture(target, previous);
        }

        int detail::deformationquality()
        {
            return gpuparticlesdeformation && gpuparticlesdeformationscale > 0 ? gpuparticlesdeformationquality : 0;
        }

        static void loaddeformationnoise()
        {
            ImageData source;
            if(!loadtexturedata("packages/noise/grass_wind.jpg", source, false) || !source.data || source.compressed) return;

            ImageData packed(source.w, source.h, 2);
            // Shift the second channel by whole texels so both streams share a bilinear fetch.
            const int dx = int(0.371f*source.w + 0.5f), dy = int(0.617f*source.h + 0.5f);
            loop(y, source.h)
            {
                const uchar *row = source.data + y*source.pitch;
                const uchar *shifted = source.data + ((y + dy)%source.h)*source.pitch;
                uchar *dest = packed.data + y*packed.pitch;
                loop(x, source.w)
                {
                    dest[2*x] = row[x*source.bpp];
                    dest[2*x + 1] = shifted[((x + dx)%source.w)*source.bpp];
                }
            }
            glGenTextures(1, &deformationnoise);
            createtexture(deformationnoise, packed.w, packed.h, packed.data, 0, 1, GL_RG8, GL_TEXTURE_2D, 0, 0, packed.pitch,
                          false, GL_RG);
            if(!checkerror("Creating the particle deformation noise")) releasedeformationnoise();
        }

        void detail::releasedeformationnoise()
        {
            if(deformationnoise) glDeleteTextures(1, &deformationnoise);
            deformationnoise = 0;
        }

        detail::DeformationBinding::DeformationBinding(bool used, bool forceNoise) : quality(used ? deformationquality() : 0)
        {
            if(!quality && !forceNoise) return;
            GLint active = 0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            texture.save();
            if(!deformationnoise) loaddeformationnoise();
            available = deformationnoise != 0;
            if(available) glBindTexture(GL_TEXTURE_2D, deformationnoise);
            else
            {
                texture.restore();
                quality = 0;
            }
            glActiveTexture_(active);
        }

        detail::DeformationBinding::~DeformationBinding()
        {
            if(!available) return;
            GLint active = 0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            texture.restore();
            glActiveTexture_(active);
        }

        void detail::DeformationBinding::upload(GLint location) const
        {
            glUniform4f_(location, float(quality), gpuparticlesdeformationscale, particlesimulationtime(), gpuparticlesdeformationnoisescale);
        }

        void detail::DeformationBinding::uploadwind(GLint location) const
        {
            if(quality >= 3)
                glUniform3f_(location, gpuparticlewindx*gpuparticlewindstrength, gpuparticlewindy*gpuparticlewindstrength,
                             gpuparticlewindz*gpuparticlewindstrength);
        }

        void render(int first, int end)
        {
            if(!rendertransparency(first, end)) renderbatches(first, end, ParticleTransparency());
        }

        static bool matcheslighting(ParticleLightingGroup group, const GPUMaterial &material)
        {
            return group == PARTICLE_ALL_LIGHTING || (group == PARTICLE_ADAPTIVE_LIGHTING) == useslitscale(material);
        }

        void detail::renderbatches(int first, int end, const ParticleTransparency &pass)
        {
            if(!initialized() || !hassubmission()) return;
            const Definitions &definitions = currentdefinitions();
            while(first < end && visiblebatchmaterial(first, definitions) < 0) ++first;
            if(first == end) return;
            const bool direct = pass.mode == PARTICLE_DIRECT;
            const bool coverage = direct && lensFlares::particleCoverageActive();
            ProfileCPUTime cpu(CPU_RENDER, direct && !drawtex);
            ProfileGPU profile(PROFILE_TRANSPARENCY, -1, direct);
            if(profilecollecting) profileviewport(direct ? vieww : pass.width, direct ? viewh : pass.height, pass.mode);
            const bool total = direct && begintiming(TOTAL_TRANSPARENCY_TIMING);
            const bool transparent = direct && begintiming(TRANSPARENT_TIMING);

            const auto &buffers = buffernames();
            const ShaderPrograms &programs = shaderprograms();

            bool forward = false, illuminated = false, deformed = false;
            for(int batch = first; batch < end; ++batch)
            {
                if(pass.geometry == PARTICLE_BILLBOARD_GEOMETRY && !particledrawable(batch)) continue;
                if(pass.geometry == PARTICLE_TRAIL_GEOMETRY && !traildrawable(batch)) continue;
                int material = visiblebatchmaterial(batch, definitions);
                if(material < 0) continue;
                const GPUMaterial &gpu = definitions.materials[material].gpu;
                if(!matcheslighting(pass.lighting, gpu)) continue;
                deformed |= gpu.deformation != 0;
                int mode = drawtex ? LIGHT_UNLIT : lightingmode(gpu);
                forward |= mode >= LIGHT_DIFFUSE;
                illuminated |= mode != LIGHT_UNLIT;
            }
            ProgramBindings previous(NUM_BINDINGS);
            GLint previousvao = 0, drawbinding = 0, textureunit = 0, texturebinding = 0, depthbinding = 0;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousvao);
            glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &drawbinding);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &textureunit);
            bool multisample = direct ? msaalight != 0 : pass.multisample;
            GLuint depth = direct ? (msaalight ? msdepthtex : gdepthtex) : pass.depth;
            GLenum depthunit = multisample ? GL_TEXTURE3 : GL_TEXTURE2;
            GLenum depthtarget = multisample ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            glActiveTexture_(depthunit);
            glGetIntegerv(multisample ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_RECTANGLE, &depthbinding);
            glBindTexture(depthtarget, depth);
            glActiveTexture_(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &texturebinding);
            ParticleTextureBinding lightingtextures[] =
            {
                { GL_TEXTURE1, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 },
                { GL_TEXTURE4, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 },
                { GL_TEXTURE5, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 },
                { GL_TEXTURE6, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 },
                { GL_TEXTURE7, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 },
                { GL_TEXTURE8, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 },
                { GL_TEXTURE9, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 },
                { GL_TEXTURE10, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 },
                { GL_TEXTURE11, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 },
                { GL_TEXTURE12, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 },
                { GL_TEXTURE13, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 },
                { GL_TEXTURE15, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 }
            };
            if(forward)
            {
                for(ParticleTextureBinding &binding : lightingtextures) binding.save();
                bindlighttiles();
                glActiveTexture_(GL_TEXTURE0);
            }

            DeformationBinding deformation(deformed);
            GLboolean depthwrite = GL_TRUE;
            glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
            bool cull = glIsEnabled(GL_CULL_FACE), blend = direct && glIsEnabled(GL_BLEND);
            GLint srcrgb = 0, dstrgb = 0, srcalpha = 0, dstalpha = 0, eqrgb = 0, eqalpha = 0;
            const GLenum blendParams[] = { GL_BLEND_SRC_RGB, GL_BLEND_DST_RGB, GL_BLEND_SRC_ALPHA, GL_BLEND_DST_ALPHA,
                                           GL_BLEND_EQUATION_RGB, GL_BLEND_EQUATION_ALPHA };
            GLint coverageBlend[6];
            bool coverageBlendEnabled = false;
            if(coverage)
            {
                coverageBlendEnabled = glIsEnabledi_(GL_BLEND, 1);
                loopi(6) glGetIntegeri_v_(blendParams[i], 1, &coverageBlend[i]);
                glEnablei_(GL_BLEND, 1);
                glBlendFuncSeparatei_(1, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
                glBlendEquationSeparatei_(1, GL_FUNC_ADD, GL_FUNC_ADD);
                lensFlares::drawParticleCoverage(true);
            }
            if(direct)
            {
                glGetIntegerv(GL_BLEND_SRC_RGB, &srcrgb);
                glGetIntegerv(GL_BLEND_DST_RGB, &dstrgb);
                glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcalpha);
                glGetIntegerv(GL_BLEND_DST_ALPHA, &dstalpha);
                glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqrgb);
                glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqalpha);
                glEnablei_(GL_BLEND, 0);
                glBlendEquationSeparatei_(0, GL_FUNC_ADD, GL_FUNC_ADD);
            }

            glDepthMask(GL_FALSE);
            glDisable(GL_CULL_FACE);
            glUseProgram_(programs.drawprogram);
            if(profileisolationactive) uploadprofileisolation(programs.drawprogram, programs.drawisolation);
            bool trails = false;
            if(pass.geometry != PARTICLE_BILLBOARD_GEOMETRY)
                for(int batch = first; batch < end && !trails; ++batch) trails = traildrawable(batch);
            if(trailsavailable())
            {
                bindbuffer(SOURCE_BINDING, TRAIL_HISTORY);
                glUniform1i_(programs.trailrender, 0);
            }
            if(trails)
            {
                glUniform1f_(programs.traildrawclock, particlesimulationtime());
                glUniform1i_(programs.traildebug, gpuparticletrailsdebug);
                glUniform2f_(programs.trailviewport, pass.reduced ? pass.width : vieww, pass.reduced ? pass.height : viewh);
            }
            deformation.upload(programs.deformationdraw);
            deformation.uploadwind(programs.drawdeformationwind);
            glUniform1i_(programs.drawshadowmasks, deformation.quality && forward && hasshadowmap() && bindshadowmasks());
            glActiveTexture_(GL_TEXTURE0);
            glUniformMatrix4fv_(programs.uniforms.viewprojection, 1, GL_FALSE, camprojmatrix.a.v);
            glUniform3f_(programs.uniforms.right, camright.x, camright.y, camright.z);
            glUniform3f_(programs.uniforms.up, camup.x, camup.y, camup.z);
            glUniform3f_(programs.uniforms.camera, camera1->o.x, camera1->o.y, camera1->o.z);
            glUniform1f_(programs.uniforms.ldrscale, ldrscale);
            glUniform1f_(programs.uniforms.brightness, particlebright);
            glUniform3f_(programs.uniforms.fogcolor, curfogcolor.x, curfogcolor.y, curfogcolor.z);
            glUniform2f_(programs.uniforms.fogdensity, curfogdensity.x, curfogdensity.y);
            glUniform4f_(programs.uniforms.radialfog, curradialfog.x, curradialfog.y, curradialfog.z, curradialfog.w);
            vec2 depthprojection = projmatrix.lineardepthscale();
            glUniform2f_(programs.uniforms.depthprojection, depthprojection.x, depthprojection.y);
            const vec depthscale = particledepthscale();
            glUniform3f_(programs.uniforms.depthscale, depthscale.x, depthscale.y, depthscale.z);
            glUniform1i_(programs.uniforms.depthformat, pass.reduced ? (pass.farDepth ? -2 : -1) : gdepthformat);
            glUniform1i_(programs.uniforms.multisample, multisample);
            glUniform1i_(programs.uniforms.soft, softparticles && depth);
            glUniform1i_(programs.uniforms.transparency, pass.mode);
            const float unlitthreshold = gpuparticlesalphathreshold, litthreshold = max(unlitthreshold, 1.0f/255.0f);
            float alphathreshold = unlitthreshold;
            glUniform1f_(programs.uniforms.alphathreshold, alphathreshold);
            glUniform2f_(programs.uniforms.sceneviewscale, pass.reduced ? float(vieww)/pass.width : 1.0f,
                         pass.reduced ? float(viewh)/pass.height : 1.0f);
            glUniform2f_(programs.uniforms.oitdepth, 1.0f/clamp(farplane/16.0f, 64.0f, 512.0f), 1.0f/max(farplane, 1));
            int atlasstate[3] = {};
            if(forward)
            {
                int cascades = 0, hints = 0, filter = 0;
                bool rectangle = false;
                bindlightingresources(cascades, hints, filter, rectangle, atlasstate);
                bindshadowmap();
                glActiveTexture_(GL_TEXTURE0);
                uploadlightingglobals(cascades, hints, filter, rectangle);
                glUniform2f_(programs.uniforms.lightingblendrange, gpuparticleslightingneardistance,
                             gpuparticleslightingneardistance + gpuparticleslightingfadedistance);
            }
            glBindVertexArray_(vao);
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, buffers[DRAW]);
            bindbuffer(POOL_BINDING, POOL);
            bindbuffer(DEST_BINDING, SORTED);
            bindbuffer(DEAD_BINDING, DRAW);
            bindbuffer(MATERIAL_BINDING, MATERIALS);
            bindbuffer(EMITTER_BINDING, EMITTERS);

            int lastblend = -1;
            bool lastpremultiplied = false;
            GLuint lasttexture = GLuint(texturebinding);
            for(int phase = pass.geometry == PARTICLE_TRAIL_GEOMETRY ? 1 : 0; phase <= int(trails); ++phase)
            {
                if(phase)
                {
                    glUniform1i_(programs.trailrender, 1);
                    glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, buffers[TRAIL_DRAW]);
                    bindbuffer(DEAD_BINDING, TRAIL_DRAW);
                    bindbuffer(DEST_BINDING, TRAIL_SORTED);
                }
                ProfileGPU profile(phase ? PROFILE_TRAILS : PROFILE_BILLBOARDS);
                TimingPass timer = phase ? TRAIL_TIMING : LIGHTING_TIMING;
                bool timed = (phase || illuminated) && begintiming(timer);
                ProfileDraws draws;
                for(int batch = first; batch < end; ++batch)
                {
                    if(phase ? !traildrawable(batch) : !particledrawable(batch)) continue;
                    int material = visiblebatchmaterial(batch, definitions);
                    if(material < 0 || (profileisolationactive && !profilevisiblematerial(material))) continue;
                    const MaterialDefinition &entry = definitions.materials[material];
                    if(!entry.tex || !entry.tex->id ||
                       (phase && (entry.gpu.lighting > LIGHT_EMISSIVE || entry.gpu.blend == BLEND_MULTIPLY))) continue;
                    if(!phase && !matcheslighting(pass.lighting, entry.gpu)) continue;
                    if(entry.tex->id != lasttexture)
                    {
                        lasttexture = entry.tex->id;
                        glBindTexture(GL_TEXTURE_2D, lasttexture);
                    }
                    int mode = drawtex ? LIGHT_UNLIT : lightingmode(entry.gpu);
                    float threshold = mode >= LIGHT_DIFFUSE ? litthreshold : unlitthreshold;
                    if(threshold != alphathreshold)
                    {
                        glUniform1f_(programs.uniforms.alphathreshold, threshold);
                        alphathreshold = threshold;
                    }
                    bool premultiplied = mode != LIGHT_UNLIT;
                    if(pass.mode != PARTICLE_WEIGHTED && (int(entry.gpu.blend) != lastblend || premultiplied != lastpremultiplied))
                    {
                        lastblend = entry.gpu.blend;
                        lastpremultiplied = premultiplied;
                        if(!direct)
                        {
                            if(lastblend == BLEND_MULTIPLY) glBlendFuncSeparatei_(0, GL_ZERO, GL_ONE_MINUS_SRC_COLOR, GL_ZERO, GL_ONE);
                            else if(lastblend == BLEND_ADDITIVE) glBlendFuncSeparatei_(0, GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
                            else glBlendFuncSeparatei_(0, GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                        }
                        else if(lastblend == BLEND_MULTIPLY)
                            glBlendFuncSeparatei_(0, GL_ZERO, GL_ONE_MINUS_SRC_COLOR, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
                        else
                        {
                            GLenum destination = lastblend == BLEND_ALPHA ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE;
                            GLenum source = premultiplied ? GL_ONE : GL_SRC_ALPHA;
                            glBlendFuncSeparatei_(0, source, destination, source, destination);
                        }
                    }
                    if(mode >= LIGHT_DIFFUSE)
                    {
                        glUniform1i_(programs.uniforms.lightingquality, min(gpuparticleslightingquality, int(entry.gpu.lightquality)));
                        if(entry.thicknesstex)
                        {
                            glActiveTexture_(GL_TEXTURE10);
                            glBindTexture(GL_TEXTURE_2D, entry.thicknesstex->id);
                        }
                        if(entry.normaltex)
                        {
                            glActiveTexture_(GL_TEXTURE11);
                            glBindTexture(GL_TEXTURE_2D, entry.normaltex->id);
                        }
                        glActiveTexture_(GL_TEXTURE0);
                    }
                    glUniform1i_(programs.uniforms.lightingmode, mode);
                    glUniform1i_(programs.uniforms.batch, batch);
                    if(profilecollecting && !drawtex)
                    {
                        const ProfilePass drawpass = phase ? PROFILE_TRAIL_DRAW : entry.gpu.blend == BLEND_ALPHA ? PROFILE_ALPHA :
                            entry.gpu.blend == BLEND_ADDITIVE ? PROFILE_ADDITIVE : PROFILE_MULTIPLY;
                        draws.draw(drawpass, material);
                    }
                    glDrawArraysIndirect_(GL_TRIANGLES, reinterpret_cast<const void *>(size_t(batch) * sizeof(DrawCommand)));
                    if(profilecollecting) draws.submitted();
                }
                draws.close();
                endtiming(timer, timed);
            }

            if(direct)
            {
                glBlendFuncSeparatei_(0, srcrgb, dstrgb, srcalpha, dstalpha);
                glBlendEquationSeparatei_(0, eqrgb, eqalpha);
                if(!blend) glDisablei_(GL_BLEND, 0);
            }
            if(coverage)
            {
                lensFlares::drawParticleCoverage(false);
                glBlendFuncSeparatei_(1, coverageBlend[0], coverageBlend[1], coverageBlend[2], coverageBlend[3]);
                glBlendEquationSeparatei_(1, coverageBlend[4], coverageBlend[5]);
                if(!coverageBlendEnabled) glDisablei_(GL_BLEND, 1);
            }
            if(cull) glEnable(GL_CULL_FACE);
            glDepthMask(depthwrite);
            glBindVertexArray_(GLuint(previousvao));
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, GLuint(drawbinding));
            glBindTexture(GL_TEXTURE_2D, GLuint(texturebinding));
            if(forward)
            {
                restorelightingresources(atlasstate);
                for(const ParticleTextureBinding &binding : lightingtextures) binding.restore();
            }
            glActiveTexture_(depthunit);
            glBindTexture(depthtarget, GLuint(depthbinding));
            glActiveTexture_(GLenum(textureunit));
            endtiming(TRANSPARENT_TIMING, transparent);
            endtiming(TOTAL_TRANSPARENCY_TIMING, total);
        }
    }
}
