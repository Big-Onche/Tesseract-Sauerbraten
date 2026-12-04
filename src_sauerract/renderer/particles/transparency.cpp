#include "../../engine/engine.h"
#include "particles.h"

extern int softparticles;

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        VARFP(gpuparticlesoit, 0, 0, 1, cleanuptransparency());
        FVARFP(gpuparticlesrenderscale, 0.25f, 0.5f, 1.0f, { cleanuptransparency(); cleanupdistortion(); });
        VARFP(gpuparticlesadaptive, 0, 1, 1, cleanuptransparency());
        VARP(gpuparticlesdepthaware, 0, 1, 1);
        FVARP(gpuparticlesdepththreshold, 0.001f, 1.0f, 16.0f);
        VARP(gpuparticlesupsamplingquality, 0, 2, 2);
        VAR(gpuparticlesoitdebug, 0, 0, 6);

        enum { HAS_EMISSION = 1, HAS_FILTER = 2, HAS_SNAPSHOT = 4, HAS_FAR_LAYER = 8 };

        struct TransparencyConfig
        {
            int sceneWidth = 0, sceneHeight = 0, width = 0, height = 0, samples = 0, depthFormat = 0, stencil = 0, features = 0;
            bool weighted = false;

            bool sameSize(const TransparencyConfig &other) const
            {
                return sceneWidth == other.sceneWidth && sceneHeight == other.sceneHeight && width == other.width && height == other.height &&
                    samples == other.samples && depthFormat == other.depthFormat && stencil == other.stencil && weighted == other.weighted;
            }

            bool reduced() const
            {
                return width != sceneWidth || height != sceneHeight;
            }
        };

        struct TransparencyTargets
        {
            GLuint accum = 0, reduction = 0, depthRanges = 0, reducedDepth = 0, snapshot = 0, snapshotDepth = 0;
            GLuint farAccum = 0, farDepth = 0;
            GLuint textures[NUM_ATTACHMENTS] = {}, farTextures[NUM_ATTACHMENTS] = {};
            size_t bytes = 0;
            TransparencyConfig config;

            void cleanup()
            {
                GLuint fbos[] = { accum, reduction, snapshot, farAccum };
                if(accum || reduction || snapshot || farAccum) glDeleteFramebuffers_(4, fbos);
                if(reducedDepth) glDeleteRenderbuffers_(1, &reducedDepth);
                if(farDepth) glDeleteRenderbuffers_(1, &farDepth);
                if(accum) glDeleteTextures(NUM_ATTACHMENTS, textures);
                if(farAccum) glDeleteTextures(NUM_ATTACHMENTS, farTextures);
                if(depthRanges) glDeleteTextures(1, &depthRanges);
                if(snapshotDepth) glDeleteTextures(1, &snapshotDepth);
                *this = TransparencyTargets();
            }
        };

        struct TransparencyState
        {
            TransparencyTargets targets;
            TransparencyConfig requested;
            bool depthprepared = false, rangesprepared = false;

            void cleanup()
            {
                targets.cleanup();
                requested = TransparencyConfig();
                depthprepared = rangesprepared = false;
            }
        };

        static TransparencyState regulartransparency, littransparency;
        static constexpr float LIT_SCALE_MIN = 0.0625f, LIT_SCALE_MAX = 0.25f, LIT_BUDGET_MS = 2.0f;
        static float litscale = LIT_SCALE_MAX;
        static bool splitresolution = false, littimingpending = false, timinghaslit = false;
        static std::vector<GLuint> littimingqueries;
        static size_t litquerycount = 0;
        static int lastlitdraw = 0;
        static double adaptivemilliseconds = -1;

        static void updatelitscale(bool active)
        {
            const bool continuous = active && totalmillis - lastlitdraw <= 500;
            // Wait for the final timestamp before reading the frame's particle transparency intervals.
            littimingpending = litquerycount > 0;
            if(littimingpending)
            {
                GLint available = 0;
                glGetQueryObjectiv_(littimingqueries[litquerycount - 1], GL_QUERY_RESULT_AVAILABLE, &available);
                if(available)
                {
                    GLuint64EXT elapsed = 0;
                    for(size_t i = 0; i < litquerycount; i += 2)
                    {
                        GLuint64EXT start = 0, end = 0;
                        glGetQueryObjectui64v_(littimingqueries[i], GL_QUERY_RESULT, &start);
                        glGetQueryObjectui64v_(littimingqueries[i + 1], GL_QUERY_RESULT, &end);
                        if(end >= start) elapsed += end - start;
                    }
                    if(timinghaslit) adaptivemilliseconds = double(elapsed)*1e-6;
                    if(continuous && timinghaslit && adaptivemilliseconds > LIT_BUDGET_MS)
                    {
                        float goal = max(LIT_SCALE_MIN, litscale*sqrtf(LIT_BUDGET_MS/float(adaptivemilliseconds)));
                        litscale = max(LIT_SCALE_MIN, litscale - min(0.008f, max(0.0005f, (litscale - goal)*0.25f)));
                    }
                    else if(continuous && timinghaslit && adaptivemilliseconds < 0.85f*LIT_BUDGET_MS)
                        litscale = min(LIT_SCALE_MAX, litscale + 0.002f);
                    litquerycount = 0;
                    littimingpending = timinghaslit = false;
                }
            }
            if(!continuous) litscale = LIT_SCALE_MAX;
        }

        static bool beginlittiming()
        {
            if(littimingpending || !hasTQ || !glQueryCounter_ || !glGenQueries_ || !glDeleteQueries_ ||
               !glGetQueryObjectiv_ || !glGetQueryObjectui64v_) return false;
            if(litquerycount == littimingqueries.size())
            {
                GLuint queries[2] = {};
                glGenQueries_(2, queries);
                if(!queries[0] || !queries[1])
                {
                    glDeleteQueries_(2, queries);
                    return false;
                }
                littimingqueries.insert(littimingqueries.end(), queries, queries + 2);
            }
            glQueryCounter_(littimingqueries[litquerycount], GL_TIMESTAMP);
            return true;
        }

        static void endlittiming(bool enabled, bool lit = false)
        {
            if(!enabled) return;
            glQueryCounter_(littimingqueries[litquerycount + 1], GL_TIMESTAMP);
            litquerycount += 2;
            timinghaslit |= lit;
        }

        void cleanuptransparency()
        {
            regulartransparency.cleanup();
            littransparency.cleanup();
            if(!littimingqueries.empty()) glDeleteQueries_(GLsizei(littimingqueries.size()), littimingqueries.data());
            littimingqueries.clear();
            litquerycount = 0;
            lastlitdraw = 0;
            splitresolution = littimingpending = timinghaslit = false;
            litscale = LIT_SCALE_MAX;
            adaptivemilliseconds = -1;
        }

        struct FramebufferBindings
        {
            GLint draw = 0, read = 0;

            FramebufferBindings()
            {
                glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
                glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
            }

            ~FramebufferBindings()
            {
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, draw);
                glBindFramebuffer_(GL_READ_FRAMEBUFFER, read);
            }
        };

        static GLenum particletarget(int samples)
        {
            return samples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
        }

        static void allocatetexture(GLuint &texture, int width, int height, int samples, GLenum format)
        {
            glGenTextures(1, &texture);
            if(samples)
            {
                glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, texture);
                glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, samples, format, width, height, GL_TRUE);
            }
            else createtexture(texture, width, height, NULL, 3, 0, format, GL_TEXTURE_RECTANGLE);
        }

        static void allocatecolors(GLuint &fbo, GLuint *textures, const TransparencyConfig &config, int samples, const bool *attachments,
                                   size_t &allocatedbytes)
        {
            const GLenum formats[] = { config.weighted ? GLenum(GL_RGBA32F) : GLenum(GL_RGBA16F),
                                       GL_R16F, GL_RGBA32F, GL_R32F, GL_RGBA16F };
            const int bytes[] = { config.weighted ? 16 : 8, 2, 16, 4, 8 };
            const size_t pixels = size_t(config.width)*config.height*max(samples, 1);
            GLenum drawbuffers[NUM_ATTACHMENTS] = {};
            glGenFramebuffers_(1, &fbo);
            glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
            loopi(NUM_ATTACHMENTS) if(attachments[i])
            {
                allocatetexture(textures[i], config.width, config.height, samples, formats[i]);
                drawbuffers[i] = GL_COLOR_ATTACHMENT0 + i;
                glFramebufferTexture2D_(GL_FRAMEBUFFER, drawbuffers[i], particletarget(samples), textures[i], 0);
                allocatedbytes += pixels*bytes[i];
            }
            glDrawBuffers_(NUM_ATTACHMENTS, drawbuffers);
        }

        static bool allocate(TransparencyTargets &targets, const TransparencyConfig &config)
        {
            if(!config.weighted && !config.reduced()) return false;
            const ShaderPrograms &programs = shaderprograms();
            const int variant = (config.samples ? PARTICLE_COMPOSE_MS : 0) | (config.reduced() ? PARTICLE_COMPOSE_REDUCED : 0);
            if(!programs.compositionprogram[variant] || (config.reduced() && !programs.depthreduceprogram) ||
               ((config.features & HAS_FAR_LAYER) && !programs.fardepthprogram) ||
               !glDrawBuffers_ || !glClearBufferfv_ || !glColorMaski_ || !glGetBooleani_v_ || !glIsEnabledi_ ||
               (config.samples && !glTexImage2DMultisample_) ||
               ((config.features & HAS_SNAPSHOT) && !glBlitFramebuffer_)) return false;
            GLint drawlimit = 0, colorlimit = 0, dualsourcelimit = 0;
            glGetIntegerv(GL_MAX_DRAW_BUFFERS, &drawlimit);
            glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &colorlimit);
            glGetIntegerv(GL_MAX_DUAL_SOURCE_DRAW_BUFFERS, &dualsourcelimit);
            if(drawlimit < NUM_ATTACHMENTS || colorlimit < NUM_ATTACHMENTS || dualsourcelimit < 1) return false;

            FramebufferBindings framebuffer;
            GLint active = 0, renderbuffer = 0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
            ParticleTextureBinding rect = { GL_TEXTURE0, GL_TEXTURE_RECTANGLE, GL_TEXTURE_BINDING_RECTANGLE, 0 },
                                   ms = { GL_TEXTURE0, GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_BINDING_2D_MULTISAMPLE, 0 };
            rect.save();
            if(config.samples) ms.save();
            clearerrors();

            targets.config = config;
            const int samples = config.reduced() ? 0 : config.samples;
            const GLenum target = particletarget(samples);
            const size_t pixels = size_t(config.width)*config.height*max(samples, 1);
            const bool attachments[] = { true, config.weighted, (config.features & HAS_EMISSION) != 0,
                                         config.weighted && (config.features & HAS_EMISSION), (config.features & HAS_FILTER) != 0 };
            allocatecolors(targets.accum, targets.textures, config, samples, attachments, targets.bytes);

            bool complete = true;
            if(config.reduced())
            {
                glGenRenderbuffers_(1, &targets.reducedDepth);
                glBindRenderbuffer_(GL_RENDERBUFFER, targets.reducedDepth);
                glRenderbufferStorage_(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, config.width, config.height);
                glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, targets.reducedDepth);
                complete = glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

                glGenFramebuffers_(1, &targets.reduction);
                glBindFramebuffer_(GL_FRAMEBUFFER, targets.reduction);
                allocatetexture(targets.depthRanges, config.width, config.height, 0, GL_RG32F);
                glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, targets.depthRanges, 0);
                glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, targets.reducedDepth);
                targets.bytes += pixels*12;
            }
            else if(config.depthFormat)
                glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, samples ? msdepthrb : gdepthrb);
            else glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, target, samples ? msdepthtex : gdepthtex, 0);
            complete = (glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) && complete;

            if(config.features & HAS_FAR_LAYER)
            {
                allocatecolors(targets.farAccum, targets.farTextures, config, 0, attachments, targets.bytes);
                glGenRenderbuffers_(1, &targets.farDepth);
                glBindRenderbuffer_(GL_RENDERBUFFER, targets.farDepth);
                glRenderbufferStorage_(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, config.width, config.height);
                glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, targets.farDepth);
                complete = (glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) && complete;
                targets.bytes += pixels*4;
            }

            if(config.features & HAS_SNAPSHOT)
            {
                glGenFramebuffers_(1, &targets.snapshot);
                glBindFramebuffer_(GL_FRAMEBUFFER, targets.snapshot);
                GLenum format = config.stencil > 1 ? GL_DEPTH24_STENCIL8 : GL_DEPTH_COMPONENT24;
                allocatetexture(targets.snapshotDepth, config.sceneWidth, config.sceneHeight, config.samples, format);
                glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, particletarget(config.samples), targets.snapshotDepth, 0);
                glDrawBuffer(GL_NONE);
                glReadBuffer(GL_NONE);
                complete = (glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) && complete;
                targets.bytes += size_t(config.sceneWidth)*config.sceneHeight*max(config.samples, 1)*4;
            }

            if(config.samples) ms.restore();
            rect.restore();
            glActiveTexture_(active);
            glBindRenderbuffer_(GL_RENDERBUFFER, renderbuffer);
            if(checkerror("Allocating particle transparency targets") && complete) return true;
            targets.cleanup();
            return false;
        }

        static int batchfeatures(int first, int end, bool &soft, ParticleGeometry geometry = PARTICLE_ALL_GEOMETRY)
        {
            const Definitions &definitions = currentdefinitions();
            int features = 0;
            soft = false;
            for(int i = first; i < end; ++i)
            {
                if(geometry == PARTICLE_BILLBOARD_GEOMETRY && !particledrawable(i)) continue;
                if(geometry == PARTICLE_TRAIL_GEOMETRY && !traildrawable(i)) continue;
                const int material = visiblebatchmaterial(i, definitions);
                if(material < 0) continue;
                const GPUMaterial &entry = definitions.materials[material].gpu;
                if(entry.blend == BLEND_ADDITIVE) features |= HAS_EMISSION;
                if(entry.blend == BLEND_MULTIPLY) features |= HAS_FILTER;
                soft |= entry.softdistance > 0;
            }
            return features;
        }

        static bool needsnapshot(const TransparencyConfig &config, bool soft)
        {
            if(config.depthFormat) return false;
            if(config.reduced()) return gpuparticlesdepthaware && gpuparticlesupsamplingquality;
            return soft || gpuparticlesoitdebug == 4;
        }

        static void setsnapshot(TransparencyConfig &config, bool soft)
        {
            config.features &= ~HAS_SNAPSHOT;
            if(needsnapshot(config, soft)) config.features |= HAS_SNAPSHOT;
        }

        static bool preparetargets(TransparencyState &state, TransparencyConfig config, bool soft, bool sharesnapshot = false,
                                   bool allowweightedfallback = true)
        {
            if(!config.weighted && !config.reduced()) return false;
            TransparencyTargets &targets = state.targets;
            TransparencyConfig &requested = state.requested;
            if(config.reduced() && gpuparticlesdepthaware && gpuparticlesupsamplingquality) config.features |= HAS_FAR_LAYER;
            if(!config.weighted && gpuparticlesoitdebug != 3) config.features &= ~HAS_EMISSION;
            setsnapshot(config, soft);
            if(sharesnapshot) config.features &= ~HAS_SNAPSHOT;
            if(requested.sameSize(config) && (requested.features & config.features) == config.features)
                return targets.accum && targets.config.weighted;
            if(requested.sameSize(config)) config.features |= requested.features;

            targets.cleanup();
            requested = config;
            if(allocate(targets, config)) return config.weighted;
            if(config.features & HAS_FAR_LAYER)
            {
                config.features &= ~HAS_FAR_LAYER;
                if(allocate(targets, config))
                {
                    conoutf(CON_WARN, "[GPU Particles] Far coverage targets unavailable. Using single-layer depth-aware reconstruction.");
                    return config.weighted;
                }
            }

            if(config.weighted && config.reduced() && allowweightedfallback)
            {
                config.weighted = false;
                if(gpuparticlesoitdebug != 3) config.features &= ~HAS_EMISSION;
                if(allocate(targets, config))
                {
                    conoutf(CON_WARN, "[GPU Particles] Weighted transparency targets unavailable. Using scaled conventional transparency.");
                    return false;
                }
                config = requested;
                config.features &= ~HAS_FAR_LAYER;
                config.width = config.sceneWidth;
                config.height = config.sceneHeight;
                setsnapshot(config, soft);
                if(allocate(targets, config))
                {
                    conoutf(CON_WARN, "[GPU Particles] Reduced transparency targets unavailable. Using full-resolution weighted transparency.");
                    return true;
                }
            }
            conoutf(CON_WARN, "[GPU Particles] Off-screen transparency targets unavailable. Using direct conventional transparency.");
            return false;
        }

        bool detail::useslitscale(const GPUMaterial &material)
        {
            return lightingmode(material) >= LIGHT_DIFFUSE || castsopticalshadow(material);
        }

        bool detail::preparetransparency()
        {
            regulartransparency.rangesprepared = littransparency.rangesprepared = false;
            splitresolution = false;
            if(drawtex || vieww <= 0 || viewh <= 0)
            {
                updatelitscale(false);
                return false;
            }
            const Definitions &definitions = currentdefinitions();
            bool active = false, lit = false;
            loopi(END_BATCHES)
            {
                int material = visiblebatchmaterial(i, definitions);
                if(material < 0) continue;
                active = true;
                lit |= useslitscale(definitions.materials[material].gpu);
            }
            if(!active)
            {
                updatelitscale(false);
                return false;
            }
            bool soft = false;
            TransparencyConfig config;
            config.weighted = gpuparticlesoit && glBlendFuncSeparatei_ && glBlendEquationSeparatei_;
            config.sceneWidth = vieww;
            config.sceneHeight = viewh;
            config.width = max(1, int(ceilf(vieww*gpuparticlesrenderscale)));
            config.height = max(1, int(ceilf(viewh*gpuparticlesrenderscale)));
            config.samples = msaalight ? msaasamples : 0;
            config.depthFormat = gdepthformat;
            config.stencil = ghasstencil;
            config.features = batchfeatures(0, END_BATCHES, soft);
            soft = soft && softparticles;
            const bool weighted = preparetargets(regulartransparency, config, soft);
            if(gpuparticlesadaptive && lit && !gpuparticlesoitdebug &&
               (!weighted || shaderprograms().weightedmergeprogram[msaalight != 0]))
            {
                config.weighted = weighted;
                // Reserve maximum-size targets and vary only the viewport and reconstruction footprint.
                config.width = max(1, int(ceilf(vieww*LIT_SCALE_MAX)));
                config.height = max(1, int(ceilf(viewh*LIT_SCALE_MAX)));
                preparetargets(littransparency, config, soft, regulartransparency.targets.snapshot != 0, false);
                splitresolution = littransparency.targets.accum && littransparency.targets.config.weighted == weighted;
            }
            updatelitscale(splitresolution);
            return weighted;
        }

        struct AttachmentState
        {
            GLint sourceRGB, destRGB, sourceAlpha, destAlpha, equationRGB, equationAlpha;
            GLboolean enabled, mask[4];

            void save(int index)
            {
                enabled = glIsEnabledi_(GL_BLEND, index);
                glGetIntegeri_v_(GL_BLEND_SRC_RGB, index, &sourceRGB);
                glGetIntegeri_v_(GL_BLEND_DST_RGB, index, &destRGB);
                glGetIntegeri_v_(GL_BLEND_SRC_ALPHA, index, &sourceAlpha);
                glGetIntegeri_v_(GL_BLEND_DST_ALPHA, index, &destAlpha);
                glGetIntegeri_v_(GL_BLEND_EQUATION_RGB, index, &equationRGB);
                glGetIntegeri_v_(GL_BLEND_EQUATION_ALPHA, index, &equationAlpha);
                glGetBooleani_v_(GL_COLOR_WRITEMASK, index, mask);
                glColorMaski_(index, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glEnablei_(GL_BLEND, index);
                glBlendEquationSeparatei_(index, GL_FUNC_ADD, GL_FUNC_ADD);
            }

            void restoremask(int index) const
            {
                glColorMaski_(index, mask[0], mask[1], mask[2], mask[3]);
            }

            void restore(int index) const
            {
                if(!enabled) glDisablei_(GL_BLEND, index);
                glBlendFuncSeparatei_(index, sourceRGB, destRGB, sourceAlpha, destAlpha);
                glBlendEquationSeparatei_(index, equationRGB, equationAlpha);
                restoremask(index);
            }
        };

        bool begintransparencypass(bool newdepth)
        {
            regulartransparency.depthprepared = littransparency.depthprepared = false;
            if(newdepth) regulartransparency.rangesprepared = littransparency.rangesprepared = false;
            // Weighted samples share one accumulation pass. Conventional ranges keep their legacy interleaving.
            return (regulartransparency.targets.config.weighted || gpuparticlesoitdebug) && rendertransparency(0, END_BATCHES);
        }

        static void preparereduceddepth(TransparencyState &state, int width, int height, bool farlayer)
        {
            const TransparencyTargets &targets = state.targets;
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, targets.reduction);
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_ALWAYS);
            glDepthMask(GL_TRUE);
            reduceparticledepth(width, height);
            if(farlayer)
            {
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, targets.farAccum);
                glDrawBuffer(GL_NONE);
                fillparticlefardepth(targets.depthRanges);
            }
            state.rangesprepared = true;
        }

        GLuint detail::sharedparticledepthranges(int width, int height)
        {
            const TransparencyTargets &targets = regulartransparency.targets;
            if(!targets.reduction || targets.config.width != width || targets.config.height != height ||
               targets.config.sceneWidth != vieww || targets.config.sceneHeight != viewh ||
               targets.config.samples != (msaalight ? msaasamples : 0)) return 0;
            if(!regulartransparency.rangesprepared)
                preparereduceddepth(regulartransparency, width, height, targets.farAccum && gpuparticlesdepthaware && gpuparticlesupsamplingquality);
            return targets.depthRanges;
        }

        static void clearaccumulation(GLuint fbo, const bool *attachments)
        {
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
            const GLfloat zero[] = { 0, 0, 0, 0 }, one[] = { 1, 1, 1, 1 };
            GLenum drawbuffers[NUM_ATTACHMENTS] = {};
            loopi(NUM_ATTACHMENTS) if(attachments[i]) drawbuffers[i] = GL_COLOR_ATTACHMENT0 + i;
            glDrawBuffers_(NUM_ATTACHMENTS, drawbuffers);
            loopi(NUM_ATTACHMENTS) if(attachments[i])
            {
                const bool transmission = i == PARTICLE_REVEAL || i == PARTICLE_FILTER;
                glClearBufferfv_(GL_COLOR, i, transmission ? one : zero);
                glBlendFuncSeparatei_(i, transmission ? GL_ZERO : GL_ONE, transmission ? GL_ONE_MINUS_SRC_COLOR : GL_ONE,
                                      transmission ? GL_ZERO : GL_ONE, transmission ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE);
            }
        }

        struct WeightedSource
        {
            ParticleTransparency pass;
            GLuint scenedepth = 0;
            bool farlayer = false;
        };

        static bool renderrange(TransparencyState &state, int first, int end, bool lit, ParticleGeometry geometry = PARTICLE_ALL_GEOMETRY,
                                ParticleLightingGroup lighting = PARTICLE_ALL_LIGHTING, WeightedSource *capture = NULL,
                                const WeightedSource *merge = NULL)
        {
            const TransparencyTargets &targets = state.targets;
            if(drawtex || !targets.accum || !hassubmission()) return false;
            const Definitions &definitions = currentdefinitions();
            while(first < end && visiblebatchmaterial(first, definitions) < 0) ++first;
            if(first == end) return true;
            const TransparencyConfig &config = targets.config;
            if(config.sceneWidth != vieww || config.sceneHeight != viewh || config.samples != (msaalight ? msaasamples : 0)) return false;
            FramebufferBindings framebuffer;
            if(GLuint(framebuffer.draw) != (msaalight ? mshdrfbo : hdrfbo)) return false;
            bool soft = false;
            const int features = batchfeatures(first, end, soft, geometry);
            TransparencyState &snapshotstate = lit && regulartransparency.targets.snapshot ? regulartransparency : state;
            const TransparencyTargets &snapshottargets = snapshotstate.targets;
            const bool snapshot = snapshottargets.snapshot && needsnapshot(config, soft && softparticles);
            const bool farlayer = targets.farAccum && gpuparticlesdepthaware && gpuparticlesupsamplingquality;
            ParticleTransparency pass;
            pass.mode = config.weighted ? PARTICLE_WEIGHTED : PARTICLE_CONVENTIONAL;
            pass.geometry = geometry;
            pass.lighting = lighting;
            pass.width = lit ? min(config.width, max(1, int(ceilf(vieww*litscale)))) : config.width;
            pass.height = lit ? min(config.height, max(1, int(ceilf(viewh*litscale)))) : config.height;
            pass.reduced = config.reduced();
            pass.multisample = !pass.reduced && config.samples;
            pass.emission = targets.textures[PARTICLE_EMISSION] && (features & HAS_EMISSION) && (config.weighted || gpuparticlesoitdebug == 3);
            pass.filter = targets.textures[PARTICLE_FILTER] && (features & HAS_FILTER);
            GLuint scenedepth = config.depthFormat ? (msaalight ? msdepthtex : gdepthtex) : snapshot ? snapshottargets.snapshotDepth : 0;
            pass.depth = pass.reduced ? targets.depthRanges : scenedepth;

            ProfileCPUTime cpu(CPU_RENDER);
            ProfileGPU profile(PROFILE_TRANSPARENCY);
            const bool total = begintiming(TOTAL_TRANSPARENCY_TIMING);
            const bool adaptivetimed = splitresolution && beginlittiming();
            if(lit) lastlitdraw = totalmillis;
            GLint viewport[4], scissorbox[4], depthfunc, active, vao, program;
            GLboolean depthwrite = GL_FALSE;
            const bool scissor = glIsEnabled(GL_SCISSOR_TEST), stencil = glIsEnabled(GL_STENCIL_TEST);
            const bool depthtest = glIsEnabled(GL_DEPTH_TEST), cull = glIsEnabled(GL_CULL_FACE);
            const bool alphacoverage = glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE);
            glGetIntegerv(GL_VIEWPORT, viewport);
            if(scissor) glGetIntegerv(GL_SCISSOR_BOX, scissorbox);
            glGetIntegerv(GL_DEPTH_FUNC, &depthfunc);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);

            AttachmentState states[NUM_ATTACHMENTS];
            const bool attachments[] = { true, config.weighted, pass.emission, config.weighted && pass.emission, pass.filter };
            loopi(NUM_ATTACHMENTS) if(attachments[i]) states[i].save(i);
            if(scissor) glDisable(GL_SCISSOR_TEST);
            if(stencil) glDisable(GL_STENCIL_TEST);
            if(alphacoverage) glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            if(cull) glDisable(GL_CULL_FACE);
            glBindVertexArray_(particlevao());
            glViewport(0, 0, pass.width, pass.height);
            const bool reducing = !state.rangesprepared && pass.reduced;
            const bool copying = !snapshotstate.depthprepared && snapshot;
            {
                ProfileGPU profile(PROFILE_DEPTH, -1, reducing || copying);
                const bool timeddepth = (reducing || copying) && begintiming(DEPTH_REDUCTION_TIMING);
                if(reducing)
                {
                    glDisablei_(GL_BLEND, 0);
                    preparereduceddepth(state, pass.width, pass.height, farlayer);
                    glDepthMask(GL_FALSE);
                    glEnablei_(GL_BLEND, 0);
                }
                if(copying)
                {
                    glBindFramebuffer_(GL_READ_FRAMEBUFFER, framebuffer.draw);
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, snapshottargets.snapshot);
                    glBlitFramebuffer_(0, 0, vieww, viewh, 0, 0, vieww, viewh, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
                    glBindFramebuffer_(GL_READ_FRAMEBUFFER, framebuffer.read);
                    snapshotstate.depthprepared = true;
                }
                endtiming(DEPTH_REDUCTION_TIMING, timeddepth);
            }
            glDepthMask(GL_FALSE);
            if(pass.reduced)
            {
                glEnable(GL_DEPTH_TEST);
                glDepthFunc(GL_LESS);
            }
            const bool rendering = begintiming(TRANSPARENT_TIMING);
            clearaccumulation(targets.accum, attachments);
            if(scissor)
            {
                // Include one extra low-resolution texel for the reconstruction taps at the scissor edge.
                const int pad = pass.reduced ? 1 : 0;
                const float sx = float(pass.width)/vieww, sy = float(pass.height)/viewh;
                const int x0 = clamp(int(floorf((scissorbox[0] - viewport[0])*sx)) - pad, 0, pass.width);
                const int y0 = clamp(int(floorf((scissorbox[1] - viewport[1])*sy)) - pad, 0, pass.height);
                const int x1 = clamp(int(ceilf((scissorbox[0] + scissorbox[2] - viewport[0])*sx)) + pad, x0, pass.width);
                const int y1 = clamp(int(ceilf((scissorbox[1] + scissorbox[3] - viewport[1])*sy)) + pad, y0, pass.height);
                glScissor(x0, y0, x1 - x0, y1 - y0);
                glEnable(GL_SCISSOR_TEST);
            }
            const bool accumulating = config.weighted && begintiming(OIT_TIMING);
            renderbatches(first, end, pass);
            if(farlayer)
            {
                if(scissor) glDisable(GL_SCISSOR_TEST);
                clearaccumulation(targets.farAccum, attachments);
                if(scissor) glEnable(GL_SCISSOR_TEST);
                pass.farDepth = true;
                renderbatches(first, end, pass);
            }
            endtiming(OIT_TIMING, accumulating);
            endtiming(TRANSPARENT_TIMING, rendering);

            glDisable(GL_DEPTH_TEST);
            if(merge)
            {
                const TransparencyTargets &source = littransparency.targets;
                const GLuint *fartextures = merge->farlayer ? source.farTextures : NULL;
                GLuint mergedepth = scenedepth ? scenedepth : merge->scenedepth;
                pass.farDepth = false;
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, targets.accum);
                composeparticles(merge->pass, source.textures, fartextures, source.depthRanges, mergedepth, &pass, targets.depthRanges);
                if(farlayer)
                {
                    pass.farDepth = true;
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, targets.farAccum);
                    composeparticles(merge->pass, source.textures, fartextures, source.depthRanges, mergedepth, &pass, targets.depthRanges);
                }
            }

            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer.draw);
            glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            if(scissor) glScissor(scissorbox[0], scissorbox[1], scissorbox[2], scissorbox[3]);
            if(stencil) glEnable(GL_STENCIL_TEST);
            if(capture)
            {
                capture->pass = pass;
                capture->scenedepth = scenedepth;
                capture->farlayer = farlayer;
            }
            else
            {
                states[PARTICLE_COLOR].restoremask(PARTICLE_COLOR);
                glBlendFuncSeparatei_(0, GL_ONE, pass.filter ? GL_SRC1_COLOR : GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                composeparticles(pass, targets.textures, farlayer ? targets.farTextures : NULL, targets.depthRanges, scenedepth);
            }

            loopi(NUM_ATTACHMENTS) if(attachments[i]) states[i].restore(i);
            if(depthtest) glEnable(GL_DEPTH_TEST);
            if(cull) glEnable(GL_CULL_FACE);
            if(alphacoverage) glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            glDepthFunc(depthfunc);
            glDepthMask(depthwrite);
            glActiveTexture_(active);
            glBindVertexArray_(vao);
            glUseProgram_(program);
            endlittiming(adaptivetimed, lit);
            endtiming(TOTAL_TRANSPARENCY_TIMING, total);
            return true;
        }

        bool detail::rendertransparency(int first, int end)
        {
            if(!splitresolution || drawtex || !hassubmission()) return renderrange(regulartransparency, first, end, false);
            const Definitions &definitions = currentdefinitions();
            bool litbillboards = false, regularbillboards = false, trails = false;
            for(int batch = first; batch < end; ++batch)
            {
                int material = visiblebatchmaterial(batch, definitions);
                if(material < 0 || (profileisolationactive && !profilevisiblematerial(material))) continue;
                if(particledrawable(batch))
                {
                    if(useslitscale(definitions.materials[material].gpu)) litbillboards = true;
                    else regularbillboards = true;
                }
                trails |= traildrawable(batch);
            }
            if(regulartransparency.targets.config.weighted)
            {
                if(litbillboards)
                {
                    if(!regularbillboards && !trails)
                    {
                        if(renderrange(littransparency, first, end, true, PARTICLE_BILLBOARD_GEOMETRY)) return true;
                    }
                    else
                    {
                        WeightedSource source;
                        if(renderrange(littransparency, first, end, true, PARTICLE_BILLBOARD_GEOMETRY, PARTICLE_ADAPTIVE_LIGHTING, &source) &&
                           renderrange(regulartransparency, first, end, false, PARTICLE_ALL_GEOMETRY, PARTICLE_REGULAR_LIGHTING, NULL, &source))
                            return true;
                    }
                }
                return renderrange(regulartransparency, first, end, false);
            }
            const auto rendergroup = [](int from, int to, bool lighting, ParticleGeometry geometry)
            {
                if(lighting && renderrange(littransparency, from, to, true, geometry)) return;
                if(renderrange(regulartransparency, from, to, false, geometry)) return;
                ParticleTransparency pass;
                pass.geometry = geometry;
                const bool timed = beginlittiming();
                renderbatches(from, to, pass);
                endlittiming(timed);
            };
            if(!litbillboards)
            {
                rendergroup(first, end, false, PARTICLE_ALL_GEOMETRY);
                return true;
            }

            int start = -1;
            bool lit = false;
            for(int batch = first; batch < end; ++batch)
            {
                if(!particledrawable(batch)) continue;
                int material = visiblebatchmaterial(batch, definitions);
                if(material < 0 || (profileisolationactive && !profilevisiblematerial(material))) continue;
                bool batchlit = useslitscale(definitions.materials[material].gpu);
                if(start >= 0 && batchlit == lit) continue;
                if(start >= 0) rendergroup(start, batch, lit, PARTICLE_BILLBOARD_GEOMETRY);
                start = batch;
                lit = batchlit;
            }
            if(start >= 0) rendergroup(start, end, lit, PARTICLE_BILLBOARD_GEOMETRY);
            if(trails) rendergroup(first, end, false, PARTICLE_TRAIL_GEOMETRY);
            return true;
        }

        size_t detail::transparencybytes()
        {
            return regulartransparency.targets.bytes + littransparency.targets.bytes;
        }

        void detail::reporttransparency()
        {
            const TransparencyTargets &targets = regulartransparency.targets;
            if(splitresolution)
            {
                conoutf(CON_INIT, "[GPU Particles] Lit render scale %.4f (%.4f-%.4f), GPU target %.3f ms",
                        litscale, LIT_SCALE_MIN, LIT_SCALE_MAX, LIT_BUDGET_MS);
                if(adaptivemilliseconds >= 0) conoutf(CON_INIT, "[GPU Particles] Transparency GPU time %.3f ms", adaptivemilliseconds);
            }
            if(!targets.accum)
            {
                conoutf(CON_INIT, "[GPU Particles] Regular transparency: direct, requested render scale %.3f", gpuparticlesrenderscale);
                return;
            }
            const TransparencyConfig &config = targets.config;
            conoutf(CON_INIT, "[GPU Particles] Transparency: %s, %dx%d of %dx%d (scale %.3f x %.3f, requested %.3f), %d sample(s), %.2f MiB",
                    config.weighted ? "weighted" : "conventional", config.width, config.height, config.sceneWidth, config.sceneHeight,
                    float(config.width)/config.sceneWidth, float(config.height)/config.sceneHeight,
                    gpuparticlesrenderscale, config.reduced() ? 1 : max(config.samples, 1), transparencybytes()/(1024.0*1024.0));
            conoutf(CON_INIT, "[GPU Particles] Attachments: %s%s%s%s%s%s%s",
                    config.weighted ? "RGBA32F accumulation, R16F revealage" : "RGBA16F premultiplied color",
                    targets.textures[PARTICLE_EMISSION] ?
                        (config.weighted ? ", RGBA32F additive + R32F smoke depth moment" : ", RGBA32F additive diagnostic") : "",
                    targets.textures[PARTICLE_FILTER] ? ", RGBA16F RGB transmission" : "",
                    config.reduced() ? ", RG32F depth range + D24 depth" : ", shared scene depth",
                    targets.farAccum ? ", far coverage layer + D24 depth" : "",
                    targets.snapshot ? (config.stencil > 1 ? ", D24S8 scene depth snapshot" : ", D24 scene depth snapshot") : "",
                    config.samples ? ", MSAA scene" : "");
        }
    }
}
