#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static constexpr int SHADOW_TARGETS = 8;
        static constexpr size_t SHADOW_MEMORY_LIMIT = 128u * 1024u * 1024u;
        static constexpr size_t SHADOW_TEXEL_BYTES = 4*sizeof(float);
        static constexpr GLenum SHADOW_FORMAT = GL_RGBA32F;
        static constexpr int SHADOW_MASK_RESOLUTION = 128;

        struct ShadowProjection
        {
            vec4 rows[3], projection;
        };

        struct SunShadow
        {
            matrix3 basis;
            vec center, bounds;
            bool valid;
        };

        struct LocalShadow
        {
            vec origin, direction;
            float radius;
            int spot;
            vec2 atlas;
        };

        static SunShadow sunshadows[MAX_SUN_SHADOWS];
        static LocalShadow localshadows[MAX_LOCAL_SHADOWS];
        static int locals, localprojections, shadowres, shadowlayers, shadowfilteroffset, activeprojections;
        static int shadowsettingres, shadowsettingslices, shadowsettingprojections;
        static GLuint shadowtexture = 0, shadowfbo = 0;
        static GLuint shadowmasks = 0, shadowmaskfbo = 0;
        static bool shadowmasksdirty = true, deformedcasters = false;
        static bool shadowactive, wantscasters;

        void detail::resetshadowframe()
        {
            shadowactive = wantscasters = false;
            deformedcasters = false;
            activeprojections = locals = localprojections = 0;
        }

        void detail::beginshadowcollection(bool casters)
        {
            wantscasters = casters;
            for(SunShadow &s : sunshadows) s.valid = false;
        }

        void addsunshadow(int split, const matrix3 &basis, const vec &center, const vec &bounds)
        {
            if(wantscasters) sunshadows[split] = { basis, center, bounds, true };
        }

        void addlocalshadow(const vec &origin, float radius, const vec &direction, int spot, const vec2 &atlas)
        {
            if(!wantscasters || gpuparticleshadowquality != 3 || locals >= gpuparticleshadowmaxlights) return;
            int faces = spot ? 1 : 6;
            if(localprojections + faces > MAX_LOCAL_PROJECTIONS) return;
            localprojections += faces;
            localshadows[locals++] = { origin, direction, radius, spot, atlas };
        }

        void detail::cleanupshadowmap()
        {
            if(shadowtexture) glDeleteTextures(1, &shadowtexture);
            if(shadowfbo) glDeleteFramebuffers_(1, &shadowfbo);
            shadowtexture = shadowfbo = 0;
            if(shadowmasks) glDeleteTextures(1, &shadowmasks);
            if(shadowmaskfbo) glDeleteFramebuffers_(1, &shadowmaskfbo);
            shadowmasks = shadowmaskfbo = 0;
            shadowmasksdirty = true;
            shadowres = shadowlayers = shadowfilteroffset = activeprojections = 0;
            shadowsettingres = shadowsettingslices = shadowsettingprojections = 0;
            shadowactive = false;
        }

        void detail::releaseshadows()
        {
            cleanupshadowmap();
            wantscasters = false;
        }

        void detail::invalidateshadowmasks()
        {
            shadowmasksdirty = true;
            deformedcasters = false;
        }

        bool detail::bindshadowmasks()
        {
            if(!deformedcasters || !shadowmasks) return false;
            glActiveTexture_(GL_TEXTURE13);
            glBindTexture(GL_TEXTURE_3D, shadowmasks);
            return true;
        }

        size_t detail::shadowmaskbytes()
        {
            return shadowmasks ? size_t(SHADOW_MASK_RESOLUTION)*SHADOW_MASK_RESOLUTION*MAX_MATERIALS : 0;
        }

        static bool prepareshadowmasks()
        {
            ProfileGPU profile(PROFILE_SHADOW_MASKS);
            if(!shadowmasksdirty) return shadowmasks != 0;
            shadowmasksdirty = false;
            if(!hasTRG || !glFramebufferTexture3D_) return false;

            ProgramBindings previous(0);
            GLint fbo = 0, vao = 0, active = 0, old3d = 0, viewport[4];
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glGetIntegerv(GL_VIEWPORT, viewport);
            ParticleTextureBinding diffuse = { GL_TEXTURE0, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 };
            ParticleTextureBinding thickness = { GL_TEXTURE1, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 };
            thickness.save();
            diffuse.save();
            glGetIntegerv(GL_TEXTURE_BINDING_3D, &old3d);
            if(!shadowmasks)
            {
                glGenTextures(1, &shadowmasks);
                glBindTexture(GL_TEXTURE_3D, shadowmasks);
                glTexImage3D_(GL_TEXTURE_3D, 0, GL_R8, SHADOW_MASK_RESOLUTION, SHADOW_MASK_RESOLUTION, MAX_MATERIALS, 0, GL_RED,
                              GL_UNSIGNED_BYTE, NULL);
                glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
                glBindTexture(GL_TEXTURE_3D, old3d);
            }
            if(!shadowmaskfbo) glGenFramebuffers_(1, &shadowmaskfbo);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, shadowmaskfbo);
            glFramebufferTexture3D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_3D, shadowmasks, 0, 0);
            bool ready = glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            if(ready)
            {
                const GLenum caps[] = { GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_CULL_FACE };
                bool enabled[sizeof(caps)/sizeof(caps[0])];
                loopi(sizeof(caps)/sizeof(caps[0]))
                {
                    enabled[i] = glIsEnabled(caps[i]);
                    if(enabled[i]) glDisable(caps[i]);
                }
                GLint blend = 0;
                glGetIntegeri_v_(GL_BLEND, 0, &blend);
                glDisablei_(GL_BLEND, 0);
                glViewport(0, 0, SHADOW_MASK_RESOLUTION, SHADOW_MASK_RESOLUTION);
                glBindVertexArray_(particlevao());
                GLuint program = shaderprograms().shadowmaskprogram;
                glUseProgram_(program);
                GLint mode = glGetUniformLocation_(program, "particleMaskMode");
                const Definitions &definitions = currentdefinitions();
                loopi(MAX_MATERIALS)
                {
                    const MaterialDefinition &entry = definitions.materials[i];
                    if(!entry.gpu.deformation || !(entry.gpu.opticalflags & 4) || !entry.tex || !entry.tex->id) continue;
                    glFramebufferTexture3D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_3D, shadowmasks, 0, i);
                    glActiveTexture_(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, entry.tex->id);
                    glActiveTexture_(GL_TEXTURE1);
                    glBindTexture(GL_TEXTURE_2D, entry.thicknesstex ? entry.thicknesstex->id : 0);
                    int flags = (entry.gpu.lighting == LIGHT_SCATTERING ? 1 : 0) | (entry.thicknesstex ? 2 : 0);
                    glUniform1i_(mode, flags);
                    glDrawArrays(GL_TRIANGLES, 0, 3);
                }
                glBindVertexArray_(vao);
                glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
                if(blend) glEnablei_(GL_BLEND, 0);
                loopi(sizeof(caps)/sizeof(caps[0])) if(enabled[i]) glEnable(caps[i]);
            }
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
            diffuse.restore();
            thickness.restore();
            glActiveTexture_(active);
            if(!ready)
            {
                glDeleteTextures(1, &shadowmasks);
                shadowmasks = 0;
            }
            return ready;
        }

        void initshadowglobals()
        {
            vec4 zero[MAX_SUN_SHADOWS];
            for(vec4 &entry : zero) entry = vec4(0, 0, 0, 0);
            matrix3 basis;
            basis.identity();
            GLOBALPARAM(particleShadowBasis, basis);
            GLOBALPARAMF(particleShadowDepth, 0, 0);
            GLOBALPARAMF(particleShadowSampling, 0, 0, 0);
            GLOBALPARAMF(particleShadowSettings, 0, 0, 0, 0);
            GLOBALPARAMV(particleShadowSun, zero, MAX_SUN_SHADOWS);
            GLOBALPARAMV(particleShadowLocalA, zero, 8);
            GLOBALPARAMV(particleShadowLocalB, zero, 8);
        }

        bool hasshadowmap()
        {
            return shadowactive && !drawtex;
        }

        void bindshadowmap()
        {
            bool active = hasshadowmap();
            GLOBALPARAMF(particleShadowSettings, active ? shadowsettingslices : 0, 1.0f / max(shadowlayers, 1), shadowfilteroffset,
                         active ? locals : 0);
            GLOBALPARAMF(particleShadowSampling, shadowres, gpuparticleshadowfilter, gpuparticleshadowquality);
            glActiveTexture_(GL_TEXTURE15);
            glBindTexture(GL_TEXTURE_3D, active ? shadowtexture : 0);
        }

        static bool allocateshadowmap(int suns, int slices, int extra)
        {
            const ShaderPrograms &programs = shaderprograms();
            GLint limit = 0;
            glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &limit);
            int resolution = min(limit, gpuparticleshadowquality <= 1 ? min(gpuparticleshadowres, 128 << gpuparticleshadowquality) :
                                 gpuparticleshadowres);
            bool prefilter = gpuparticleshadowquality == 3 && gpuparticleshadowfilter && programs.kernels[SHADOW_FILTER];
            int layersperprojection = slices*(prefilter ? 2 : 1);
            int minimum = suns ? suns : min(extra, 6);
            while(resolution > 128 && size_t(resolution)*resolution*minimum*layersperprojection*SHADOW_TEXEL_BYTES > SHADOW_MEMORY_LIMIT)
                resolution /= 2;
            if(!resolution || !glFramebufferTexture3D_ || !glClearBufferfv_ || !hasTF || !hasAFBO) return false;
            int budget = int(min(size_t(limit), SHADOW_MEMORY_LIMIT / (size_t(resolution)*resolution*SHADOW_TEXEL_BYTES))) / layersperprojection;
            if(budget <= 0 || suns > budget) return false;
            int projections = min(budget, max(suns, ((suns + extra + 7)/8)*8));
            if(!extra) projections = suns;
            if(shadowtexture && shadowsettingres == resolution && shadowsettingslices == slices && shadowsettingprojections >= projections &&
               prefilter == (shadowfilteroffset > 0))
                return true;

            cleanupshadowmap();
            shadowsettingres = resolution;
            shadowsettingslices = slices;
            shadowsettingprojections = projections;
            shadowlayers = projections*layersperprojection;
            shadowfilteroffset = prefilter ? projections*slices : 0;
            shadowres = resolution;
            glGenTextures(1, &shadowtexture);
            glBindTexture(GL_TEXTURE_3D, shadowtexture);
            glTexImage3D_(GL_TEXTURE_3D, 0, SHADOW_FORMAT, resolution, resolution, shadowlayers, 0, GL_RGBA, GL_FLOAT, NULL);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
            glGenFramebuffers_(1, &shadowfbo);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, shadowfbo);
            glFramebufferTexture3D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_3D, shadowtexture, 0, 0);
            if(glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) return true;
            cleanupshadowmap();
            return false;
        }

        static void setshadowprojection(GLuint program, const ShadowProjection &projection)
        {
            glUniform4fv_(glGetUniformLocation_(program, "shadowRows"), 3, projection.rows[0].v);
            glUniform4fv_(glGetUniformLocation_(program, "shadowProjection"), 1, projection.projection.v);
        }

        static void rendershadowprojection(const ShadowProjection &projection, int index, int slices, ProfilePass pass)
        {
            const ShaderPrograms &programs = shaderprograms();
            GLuint cull = programs.kernels[SHADOW_CULL];
            {
                ProfileGPU profile(PROFILE_SHADOW_CULL);
                glUseProgram_(cull);
                setshadowprojection(cull, projection);
                GLint side = glGetUniformLocation_(cull, "shadowAliveSide");
                glUniform1i_(side, -1);
                glDispatchCompute_(1, 1, 1);
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                glUniform1i_(side, aliveside());
                glDispatchComputeIndirect_(0);
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
            }

            ProfileGPU profile(pass);
            glUseProgram_(programs.shadowprogram);
            setshadowprojection(programs.shadowprogram, projection);
            glUniform1i_(glGetUniformLocation_(programs.shadowprogram, "shadowSliceCount"), slices);
            GLenum targets[SHADOW_TARGETS];
            const GLfloat clear[4] = { 0, 0, 0, 1 };
            for(int first = 0; first < slices; first += SHADOW_TARGETS)
            {
                int count = min(slices - first, SHADOW_TARGETS);
                loopi(SHADOW_TARGETS)
                {
                    targets[i] = GL_COLOR_ATTACHMENT0 + i;
                    glFramebufferTexture3D_(GL_DRAW_FRAMEBUFFER, targets[i], GL_TEXTURE_3D, i < count ? shadowtexture : 0, 0,
                                            i < count ? index*slices + first + i : 0);
                }
                glDrawBuffers_(count, targets);
                loopi(count) glClearBufferfv_(GL_COLOR, i, clear);
                glUniform1i_(glGetUniformLocation_(programs.shadowprogram, "shadowFirstSlice"), first);
                glDrawArraysIndirect_(GL_TRIANGLES, 0);
            }
        }

        static bool preparecasters()
        {
            const auto &buffers = buffernames();
            const ShaderPrograms &programs = shaderprograms();
            if(!allocateshadowcandidates()) return false;
            ProfileGPU profile(PROFILE_SHADOW_CULL);
            bindbuffer(EXTRA_BINDING, SHADOW_CANDIDATES);
            glUseProgram_(programs.kernels[SHADOW_CULL]);
            GLint side = glGetUniformLocation_(programs.kernels[SHADOW_CULL], "shadowAliveSide");
            GLint phase = glGetUniformLocation_(programs.kernels[SHADOW_CULL], "shadowCullPhase");
            glUniform1i_(phase, 1);
            glDispatchCompute_(1, 1, 1);
            if(profilecollecting) profilecountdispatch();
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glUniform1i_(side, aliveside());
            glUniform1i_(phase, 2);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, buffers[DISPATCH]);
            glDispatchComputeIndirect_(0);
            if(profilecollecting) profilecountdispatch();
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glUniform1i_(phase, 3);
            glDispatchCompute_(1, 1, 1);
            if(profilecollecting) profilecountdispatch();
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
            glUniform1i_(phase, 0);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, buffers[SHADOW_CANDIDATES]);
            return true;
        }

        static void filtershadowmap(int layers)
        {
            const ShaderPrograms &programs = shaderprograms();
            const GLenum params[] = { GL_IMAGE_BINDING_NAME, GL_IMAGE_BINDING_LEVEL, GL_IMAGE_BINDING_LAYERED, GL_IMAGE_BINDING_LAYER,
                                      GL_IMAGE_BINDING_ACCESS, GL_IMAGE_BINDING_FORMAT };
            GLint previous[sizeof(params)/sizeof(params[0])];
            loopi(sizeof(params)/sizeof(params[0])) glGetIntegeri_v_(params[i], 0, &previous[i]);
            ProfileGPU profile(PROFILE_SHADOW_FILTER);
            bool timed = begintiming(FILTER_TIMING);
            glMemoryBarrier_(GL_FRAMEBUFFER_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
            glBindImageTexture_(0, shadowtexture, 0, GL_TRUE, 0, GL_READ_WRITE, SHADOW_FORMAT);
            GLuint program = programs.kernels[SHADOW_FILTER];
            glUseProgram_(program);
            glUniform1i_(glGetUniformLocation_(program, "shadowFilterOffset"), shadowfilteroffset);
            glUniform1i_(glGetUniformLocation_(program, "shadowFilterResolution"), shadowres);
            glDispatchCompute_((shadowres + 7)/8, (shadowres + 7)/8, layers);
            if(profilecollecting) profilecountdispatch();
            glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT);
            endtiming(FILTER_TIMING, timed);
            if(previous[0]) glBindImageTexture_(0, previous[0], previous[1], previous[2], previous[3], previous[4], previous[5]);
            else glBindImageTexture_(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, SHADOW_FORMAT);
        }

        void detail::rendershadowmap(bool deformed)
        {
            const auto &buffers = buffernames();
            int suns = 0;
            loopi(MAX_SUN_SHADOWS) if(sunshadows[i].valid) ++suns;
            if(!suns && !localprojections) return;
            int slices = gpuparticleshadowquality <= 1 ? 2 : gpuparticleshadowslices;
            ProfileGPU profile(PROFILE_SHADOWS);
            DeformationBinding deformation(deformed);

            GLint oldfbo = 0, active = 0, oldtexture = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &oldfbo);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glActiveTexture_(GL_TEXTURE15);
            glGetIntegerv(GL_TEXTURE_BINDING_3D, &oldtexture);
            GLuint previoustexture = shadowtexture;
            bool allocated = allocateshadowmap(suns, slices, localprojections);
            if(oldtexture == GLint(previoustexture) && previoustexture != shadowtexture) oldtexture = 0;
            if(!allocated)
            {
                glBindTexture(GL_TEXTURE_3D, oldtexture);
                glActiveTexture_(active);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, oldfbo);
                return;
            }
            glBindTexture(GL_TEXTURE_3D, shadowtexture);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, gpuparticleshadowfilter ? GL_LINEAR : GL_NEAREST);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, gpuparticleshadowfilter ? GL_LINEAR : GL_NEAREST);
            glBindTexture(GL_TEXTURE_3D, 0);
            glActiveTexture_(active);
            deformedcasters = deformation.quality != 0;
            bool masksready = deformedcasters && prepareshadowmasks();

            ProgramBindings previous(NUM_BINDINGS);
            GLint oldvao = 0, olddraw = 0, olddispatch = 0, viewport[4];
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &oldvao);
            glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &olddraw);
            glGetIntegerv(GL_DISPATCH_INDIRECT_BUFFER_BINDING, &olddispatch);
            glGetIntegerv(GL_VIEWPORT, viewport);
            const GLenum disabled[] = { GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_CULL_FACE };
            bool enabled[sizeof(disabled)/sizeof(disabled[0])];
            loopi(sizeof(disabled)/sizeof(disabled[0]))
            {
                enabled[i] = glIsEnabled(disabled[i]);
                if(enabled[i]) glDisable(disabled[i]);
            }
            const GLenum blendparams[] = { GL_BLEND, GL_BLEND_SRC_RGB, GL_BLEND_DST_RGB, GL_BLEND_SRC_ALPHA, GL_BLEND_DST_ALPHA,
                                           GL_BLEND_EQUATION_RGB, GL_BLEND_EQUATION_ALPHA };
            GLint blendstate[SHADOW_TARGETS][7];
            loopi(min(slices, SHADOW_TARGETS))
            {
                loopj(7) glGetIntegeri_v_(blendparams[j], i, &blendstate[i][j]);
                glEnablei_(GL_BLEND, i);
                glBlendFuncSeparatei_(i, GL_ONE, GL_ONE, GL_ONE, GL_ONE);
                glBlendEquationSeparatei_(i, GL_FUNC_ADD, GL_MIN);
            }

            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, shadowfbo);
            glViewport(0, 0, shadowres, shadowres);
            glBindVertexArray_(particlevao());
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, buffers[SHADOW_DRAW]);
            bindbuffer(POOL_BINDING, POOL);
            bindbuffer(SOURCE_BINDING, Buffer(ALIVE_A + aliveside()));
            bindbuffer(DEST_BINDING, KEYS);
            bindbuffer(DEAD_BINDING, SHADOW_DRAW);
            bindbuffer(COUNTER_BINDING, COUNTERS);
            bindbuffer(MATERIAL_BINDING, MATERIALS);
            bindbuffer(EMITTER_BINDING, EMITTERS);
            const ShaderPrograms &programs = shaderprograms();
            ParticleTextureBinding masks = { GL_TEXTURE13, GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D, 0 };
            if(masksready)
            {
                masks.save();
                bindshadowmasks();
            }
            glUseProgram_(programs.shadowprogram);
            deformation.upload(programs.deformationshadow);
            deformation.uploadwind(programs.shadowdeformationwind);
            glUniform1i_(programs.shadowmasksavailable, masksready);
            glUseProgram_(programs.kernels[SHADOW_CULL]);
            deformation.upload(programs.deformationcull);

            bool timed = begintiming(SHADOW_TIMING);
            vec4 sun[MAX_SUN_SHADOWS], local[MAX_LOCAL_SHADOWS];
            for(vec4 &entry : sun) entry = vec4(0, 0, 0, 0);
            for(vec4 &entry : local) entry = vec4(0, 0, 0, 0);
            activeprojections = 0;
            bool castersready = preparecasters();
            loopi(castersready ? MAX_SUN_SHADOWS : 0)
            {
                const SunShadow &s = sunshadows[i];
                if(!s.valid) continue;
                float step = 2*s.bounds.x/max(shadowres - 4, 1);
                vec center(floorf(s.center.x/step + 0.5f)*step, floorf(s.center.y/step + 0.5f)*step, s.center.z);
                float scale = 2/(step*shadowres), invdepth = 0.5f/s.bounds.z;
                ShadowProjection proj = { { vec4(s.basis.rowx(), -center.x), vec4(s.basis.rowy(), -center.y),
                                            vec4(vec(s.basis.rowz()).neg(), center.z + s.bounds.z) }, vec4(scale, scale, invdepth, 0) };
                int index = activeprojections++;
                sun[i] = vec4(0.5f - 0.5f*scale*center.x, 0.5f - 0.5f*scale*center.y, 0.5f*scale, index*slices + 1);
                GLOBALPARAM(particleShadowBasis, s.basis);
                GLOBALPARAMF(particleShadowDepth, (center.z + s.bounds.z)*invdepth, -invdepth);
                rendershadowprojection(proj, index, slices, PROFILE_SUN);
            }
            loopi(castersready ? locals : 0)
            {
                const LocalShadow &l = localshadows[i];
                int faces = l.spot ? 1 : 6;
                if(activeprojections + faces > shadowsettingprojections) continue;
                local[i] = vec4(l.atlas.x, l.atlas.y, activeprojections*slices + 1, l.spot ? 1 : 0);
                loopj(faces)
                {
                    vec x(0, 0, 0), y(0, 0, 0), z(0, 0, 0);
                    float scale = 1;
                    if(l.spot)
                    {
                        vec bend(l.direction);
                        bend.z += l.direction.z < 0 ? -1 : 1;
                        bend.div(1 + fabsf(l.direction.z));
                        x = vec(1, 0, 0).madd(bend, -l.direction.x);
                        y = vec(0, 1, 0).madd(bend, -l.direction.y);
                        z = l.direction;
                        scale = cotan360(l.spot);
                    }
                    else
                    {
                        const int axes[3][2] = { {2, 1}, {0, 2}, {0, 1} };
                        int axis = j/2;
                        x[axes[axis][0]] = y[axes[axis][1]] = 1;
                        z[axis] = j%2 ? -1 : 1;
                    }
                    ShadowProjection proj = { { vec4(x, -x.dot(l.origin)), vec4(y, -y.dot(l.origin)), vec4(z, -z.dot(l.origin)) },
                                              vec4(scale, scale, 1/l.radius, 1) };
                    rendershadowprojection(proj, activeprojections++, slices, PROFILE_LOCAL);
                }
            }
            endtiming(SHADOW_TIMING, timed);
            shadowactive = activeprojections > 0;
            GLOBALPARAMV(particleShadowSun, sun, MAX_SUN_SHADOWS);
            GLOBALPARAMV(particleShadowLocalA, local, 8);
            GLOBALPARAMV(particleShadowLocalB, local + 8, 8);

            loopi(min(slices, SHADOW_TARGETS))
            {
                const GLint *state = blendstate[i];
                glBlendFuncSeparatei_(i, state[1], state[2], state[3], state[4]);
                glBlendEquationSeparatei_(i, state[5], state[6]);
                if(!state[0]) glDisablei_(GL_BLEND, i);
            }
            loopi(sizeof(disabled)/sizeof(disabled[0])) if(enabled[i]) glEnable(disabled[i]);
            glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, oldfbo);
            if(shadowactive && shadowfilteroffset) filtershadowmap(activeprojections*slices);
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, olddraw);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, olddispatch);
            glBindVertexArray_(oldvao);
            if(masksready) masks.restore();
            glActiveTexture_(GL_TEXTURE15);
            glBindTexture(GL_TEXTURE_3D, oldtexture);
            glActiveTexture_(active);
        }

        ShadowStats detail::shadowstats()
        {
            double memory = shadowres*double(shadowres)*shadowlayers*SHADOW_TEXEL_BYTES/(1024*1024);
            return { activeprojections, shadowsettingprojections, shadowres, shadowsettingslices, memory };
        }

        GLuint detail::shadowdebugtexture()
        {
            return shadowtexture;
        }

        float detail::shadowdebuglayer()
        {
            int projection = min(gpuparticleshadowdebugprojection, activeprojections - 1);
            return (projection*shadowsettingslices + min(gpuparticleshadowdebug, shadowsettingslices) - 0.5f)/shadowlayers;
        }
    }
}
