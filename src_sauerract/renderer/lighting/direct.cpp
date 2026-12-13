#include "../../engine/engine.h"
#include "../profiler.h"
#include "../raytracing/raytracing.h"
#include "../renderer.h"
#include "../shadows/shadows.h"
#include "../skylight.h"
#include "deferred.h"
#include "lighting.h"
#include "lighttypes.h"
#include "gi/gi.h"
#include "baking/lightmap.h"
#include "probes/probes.h"

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            enum { SIGNAL_COUNT = 3, CURRENT_DIRECT_TAIL = 2, BAKED_UNIT = 26, AO_UNIT = 27 };
            const GLenum signalattachments[SIGNAL_COUNT] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
            struct SignalBuffers
            {
                GLuint fbo, textures[SIGNAL_COUNT];
                int width, height, samples, mask;
                bool split;

                void cleanup()
                {
                    if(fbo) glDeleteFramebuffers_(1, &fbo);
                    glDeleteTextures(SIGNAL_COUNT, textures);
                    *this = {};
                }

                bool setup(int w, int h, int count, int attachments, bool separate)
                {
                    if(width == w && height == h && samples == count && mask == attachments && split == separate) return fbo != 0;
                    cleanup();
                    width = w;
                    height = h;
                    samples = count;
                    mask = attachments;
                    split = separate;

                    const GLenum target = samples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
                    GLint previousfbo, previoustexture;
                    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousfbo);
                    glGetIntegerv(samples ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_RECTANGLE, &previoustexture);
                    glGenFramebuffers_(1, &fbo);
                    if(!fbo) return false;
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
                    GLenum drawbuffers[SIGNAL_COUNT] = { GL_NONE, GL_NONE, GL_NONE };
                    GLint allocatedsamples = 0;
                    bool complete = true;
                    loopi(SIGNAL_COUNT) if(mask & (1 << i))
                    {
                        glGenTextures(1, &textures[i]);
                        if(!textures[i])
                        {
                            complete = false;
                            break;
                        }
                        glBindTexture(target, textures[i]);
                        // Raw linear HDR can exceed the range of half floats before fog and the final clamp.
                        const bool tail = !split && i == CURRENT_DIRECT_TAIL;
                        const GLenum format = tail ? GL_RG32F : GL_RGBA32F;
                        if(samples)
                        {
                            glTexImage2DMultisample_(target, samples, format, width, height, GL_TRUE);
                            glGetTexLevelParameteriv(target, 0, GL_TEXTURE_SAMPLES, &allocatedsamples);
                            complete &= allocatedsamples == samples;
                        }
                        else
                        {
                            glTexImage2D(target, 0, format, width, height, 0, tail ? GL_RG : GL_RGBA, GL_FLOAT, nullptr);
                            glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                            glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                            glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                            glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                        }
                        drawbuffers[i] = signalattachments[i];
                        glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, signalattachments[i], target, textures[i], 0);
                    }
                    glDrawBuffers_(SIGNAL_COUNT, drawbuffers);
                    complete &= glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
                    glBindTexture(target, previoustexture);
                    if(complete) return true;

                    glDeleteFramebuffers_(1, &fbo);
                    glDeleteTextures(SIGNAL_COUNT, textures);
                    fbo = 0;
                    memset(textures, 0, sizeof(textures));
                    return false;
                }
            };

            SignalBuffers nativecapture, reducedcapture[2], packedcapture[2][2];
            Shader *checkerboardshader;
            ivec2 failedpackedsize[2];
            string resolutionprofile;
            bool hasresolutionprofile;

            void releasepackedcapture(int index)
            {
                for(SignalBuffers &buffer : packedcapture[index]) if(buffer.mask) buffer.cleanup();
            }

            void resetscaledlighting(int index)
            {
                if(reducedcapture[index].mask) reducedcapture[index].cleanup();
                releasepackedcapture(index);
                failedpackedsize[index] = ivec2(0, 0);
                cleanupscaledhistory(1 << index);
                invalidatelightinghistory(1 << index);
            }

            struct ScopedLightBindings
            {
                GLint generic;
                struct Binding
                {
                    GLint name;
                    GLint64 offset, size;
                } previous[3] = {};

                explicit ScopedLightBindings(const LightStorage &storage)
                {
                    const GLuint buffers[] = { storage.staticbuffer, storage.dynamicbuffer, storage.localgrid };
                    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                    loopi(3)
                    {
                        const GLuint index = STATIC_LIGHT_BINDING + i;
                        Binding &binding = previous[i];
                        glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, index, &binding.name);
                        if(binding.name)
                        {
                            glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, index, &binding.offset);
                            glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, index, &binding.size);
                        }
                        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, buffers[i]);
                    }
                }

                ~ScopedLightBindings()
                {
                    loopi(3)
                    {
                        const GLuint index = STATIC_LIGHT_BINDING + i;
                        const Binding &binding = previous[i];
                        if(binding.size)
                            glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, index, GLuint(binding.name), GLintptr(binding.offset),
                                               GLsizeiptr(binding.size));
                        else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, GLuint(binding.name));
                    }
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
                }
            };

            void drawopaquesamples(const DirectLayout &layout, int samplecount)
            {
                if(layout.mode == RESOLVE) LOCALPARAMI(physicalSamples, samplecount);
                if(layout.mode == MASKED_SAMPLES || layout.mode == RESOLVE_MASKED_SIGNALS)
                {
                    glEnable(GL_SAMPLE_MASK);
                    loopi(samplecount)
                    {
                        glSampleMaski_(0, 1u << i);
                        LOCALPARAMI(physicalSample, i);
                        screenquad();
                    }
                    glSampleMaski_(0, ~0u);
                    glDisable(GL_SAMPLE_MASK);
                }
                else screenquad();
            }

            struct ScopedSignalTextures
            {
                GLenum target;
                int first, count;
                GLint textures[5], samplers[5];

                ScopedSignalTextures(GLenum target, int first, int count, const GLuint *signals) : target(target), first(first), count(count)
                {
                    const GLenum binding = target == GL_TEXTURE_3D ? GL_TEXTURE_BINDING_3D :
                                           target == GL_TEXTURE_RECTANGLE ? GL_TEXTURE_BINDING_RECTANGLE : GL_TEXTURE_BINDING_2D_MULTISAMPLE;
                    loopi(count)
                    {
                        glActiveTexture_(GL_TEXTURE0 + first + i);
                        glGetIntegerv(binding, &textures[i]);
                        glGetIntegeri_v_(GL_SAMPLER_BINDING, first + i, &samplers[i]);
                        glBindSampler_(first + i, 0);
                        if(signals) glBindTexture(target, signals[i]);
                    }
                    glActiveTexture_(GL_TEXTURE0);
                }

                ~ScopedSignalTextures()
                {
                    loopi(count)
                    {
                        glActiveTexture_(GL_TEXTURE0 + first + i);
                        glBindTexture(target, textures[i]);
                        glBindSampler_(first + i, samplers[i]);
                    }
                    glActiveTexture_(GL_TEXTURE0);
                }
            };

            void bindupsampleparams(int upscale, int samples)
            {
                LOCALPARAMI(physicalUpscaleSignals, upscale);
                if(upscale && !gdepthformat && samples > 0 && msaapositions.length() >= samples)
                    LOCALPARAMV(physicalUpscaleSamplePositions, msaapositions.getbuf(), min(samples, 16));
            }

            void displaysignals(Shader &program, DirectLayout layout, int samplecount, bool temporal, bool statistics,
                                const TemporalOutput &history, const SpatialOutput &filtered, bool spatialdebug, GLuint reflections,
                                int scaled, int upscale, bool compact, const GLuint *reconstructed,
                                GLuint bakedtexture, int bakemode, const vec &aoparams, bool probeinput, int hints)
            {
                if(layout.mode == RESOLVE_MASKED_SIGNALS || layout.mode == RESOLVE_PER_SAMPLE_SIGNALS) layout.mode = RESOLVE;
                const double firstdraw = shadercompileprofile ? beginshaderfirstdraw(program) : 0;
                {
                    const bool debug = temporal && (spatialdebug || statistics || lightingtemporaldebug);
                    const int signal = lightingtemporalsignal;
                    GLuint results[] = { history.direct, history.sky, history.geometry };
                    if(spatialdebug)
                    {
                        const int selected = lightingspatialsignal;
                        results[0] = selected == 0 ? history.direct : history.sky;
                        results[1] = filtered.radiance[selected];
                        results[2] = lightingspatialdebug == 3 ? history.variance : filtered.variance[selected];
                    }
                    else if(statistics)
                    {
                        results[0] = signal == 0 ? history.direct : history.sky;
                        results[1] = history.moments[signal];
                        results[2] = history.variance;
                    }
                    else if(!debug)
                    {
                        if(filtered.radiance[0]) results[0] = filtered.radiance[0];
                        if(filtered.radiance[1]) results[1] = filtered.radiance[1];
                    }
                    if(!debug && (compact || layout.mode == RESOLVE))
                        loopi(2) if(scaled & (1 << i)) results[i] = reconstructed[i];
                    const ScopedSignalTextures binding(GL_TEXTURE_RECTANGLE, 8, debug ? 3 : temporal ? 2 : 0, results);
                    program.set();
                    if(layout.indirect) LOCALPARAMI(physicalGIState, bakedtexture != 0, bakemode);
                    LOCALPARAMI(physicalRadianceHintCount, hints);
                    if(layout.indirect == 2) LOCALPARAMI(physicalProbeInput, probeinput);
                    LOCALPARAM(physicalAOParams, aoparams);
                    if(spatialdebug)
                    {
                        const bool inputvariance = lightingspatialdebug == 3;
                        const bool available = results[0] && (lightingspatialdebug < 3 ||
                                               (results[2] && (!inputvariance || (filtered.inputstatistics & (1 << lightingspatialsignal)))));
                        const int channel = inputvariance && lightingspatialsignal == 1 && filtered.inputstatistics == TEMPORAL_ALL ? 1 : 0;
                        LOCALPARAMI(physicalSpatialDebug, lightingspatialdebug, available, channel, results[1] != 0);
                    }
                    else if(statistics)
                    {
                        const bool available = results[0] && (lightingvariancedebug == 4 ||
                                               (lightingvariancedebug == 3 ? results[2] && (filtered.inputstatistics & (1 << signal)) : results[1]));
                        const int channel = signal == 1 && filtered.inputstatistics == TEMPORAL_ALL ? 1 : 0;
                        LOCALPARAMI(physicalVarianceDebug, lightingvariancedebug, available, channel);
                    }
                    else if(temporal)
                    {
                        LOCALPARAMI(physicalTemporalSignals, (history.direct ? TEMPORAL_DIRECT : 0) | (history.sky ? TEMPORAL_SKY : 0));
                        if(!debug)
                        {
                            LOCALPARAMI(physicalSpatialSignals, filtered.signals);
                            LOCALPARAMI(physicalScaledSignals, scaled);
                            if(scaled && (compact || layout.mode == RESOLVE))
                                bindupsampleparams(upscale, layout.mode == RESOLVE ? 0 : samplecount);
                            LOCALPARAMI(physicalCompactCapture, compact);
                        }
                        LOCALPARAMF(physicalMaterialScale, pbrroughnessscale, pbrspecularscale);
                        LOCALPARAMI(physicalReflections, reflections ? 1 : 0);
                        LOCALPARAMI(physicalFullbright, editmode && fullbright);
                        if(lightingtemporaldebug)
                            LOCALPARAMI(physicalTemporalDebug, lightingtemporaldebug, lightingtemporalsignal, lightingtemporalreason);
                    }
                    const profiling::Pass pass = !temporal || debug ? profiling::PHYSICAL_SIGNAL_DEBUG :
                                                 upscale ? profiling::PHYSICAL_UPSCALE_COMPOSITE : profiling::PHYSICAL_TEMPORAL_COMPOSITE;
                    profiling::Scope timer(pass);
                    if(debug) screenquad();
                    else drawopaquesamples(layout, samplecount);
                }
                if(firstdraw) endshaderfirstdraw(program, firstdraw);
            }
        }

        FVARFP(lightingresolution, 0.25f, 1.0f, 1.0f, resetscaledlighting(0));
        FVARFP(skylightingresolution, 0.25f, 1.0f, 1.0f, resetscaledlighting(1));
        VARFP(lightingcheckerboard, 0, 1, 1, resetscaledlighting(0));
        VARFP(skylightingcheckerboard, 0, 1, 1, resetscaledlighting(1));
        VAR(lightingcheckerboarddebug, 0, 0, 6);
        VAR(lightingcheckerboardsignal, 0, 0, 1);
        VARP(lightingupscale, 0, 1, 1);
        VARP(skylightingupscale, 0, 1, 1);
        VAR(lightingresolutiondebug, 0, 0, 8);
        // Optional isolated capture draws. The production draw overwrites their outputs before reconstruction.
        VAR(lightingtraceprofile, 0, 0, 5);
        extern int lightingsky;

        void cleanupsignals()
        {
            if(nativecapture.mask) nativecapture.cleanup();
            loopi(2)
            {
                if(reducedcapture[i].mask) reducedcapture[i].cleanup();
                releasepackedcapture(i);
                failedpackedsize[i] = ivec2(0, 0);
            }
            checkerboardshader = nullptr;
            hasresolutionprofile = false;
        }

        bool setupsignals(int samples, bool split, int compactmask, bool fused)
        {
            if(fused)
            {
                if(nativecapture.mask) nativecapture.cleanup();
                return true;
            }
            if(!glDrawBuffers_ || (samples && !glTexImage2DMultisample_)) return false;
            const int mask = compactmask ? compactmask : (1 << SIGNAL_COUNT) - 1;
            const bool changed = nativecapture.width != vieww || nativecapture.height != viewh || nativecapture.samples != samples ||
                                 nativecapture.mask != mask || nativecapture.split != split;
            if(nativecapture.setup(vieww, viewh, samples, mask, split)) return true;
            if(changed) conoutf(CON_WARN, "Physical lighting could not allocate its lighting signals. Using the fused lighting pass.");
            return false;
        }

        static Shader *loadcheckerboardshader(int samples, bool debug)
        {
            defformatstring(name, "physicallighting_checkerboard_%d_%d_%d", int(samples != 0), gdepthformat, int(debug));
            const char *command = "exec sauerract/config/glsl/lighting/checkerboard.cfg; physicallightcheckerboardshader %s %d %d";
            Shader *shader = generateshader(name, command, name, int(samples != 0), int(debug));
            return shader != nullshader ? shader : nullptr;
        }

        int scaleddiagnosticrequests()
        {
            int signals = lightingcheckerboarddebug ? 1 << lightingcheckerboardsignal : 0;
            if(lightingresolutiondebug)
                signals |= 1 << (lightingresolutiondebug <= 2 ? lightingresolutiondebug - 1 : lightingtemporalsignal);
            if(lightingtraceprofile) signals |= TEMPORAL_DIRECT;
            return signals;
        }

        int setupscaledlighting(int samples, int demand)
        {
            const float scales[] = { lightingresolution, skylightingresolution };
            const bool packed[] = { (demand & TEMPORAL_DIRECT) && lightingcheckerboard, (demand & TEMPORAL_SKY) && skylightingcheckerboard };
            checkerboardshader = (packed[0] || packed[1]) && hwtexunits >= 8 ? loadcheckerboardshader(samples, false) : nullptr;
            int signals = 0;
            loopi(2)
            {
                if(!(demand & (1 << i)))
                {
                    if(reducedcapture[i].mask || packedcapture[i][0].mask || packedcapture[i][1].mask) resetscaledlighting(i);
                    continue;
                }
                const int w = max(1, int(ceilf(vieww*scales[i]))), h = max(1, int(ceilf(viewh*scales[i])));
                SignalBuffers &buffer = reducedcapture[i];
                bool checkerboard = packed[i] && checkerboardshader && (w > 1 || h > 1);
                const bool changed = buffer.width != w || buffer.height != h;
                const bool waspacked = packedcapture[i][0].fbo && packedcapture[i][1].fbo;
                if((!checkerboard && waspacked) || (changed && buffer.mask)) resetscaledlighting(i);
                if(checkerboard && failedpackedsize[i] != ivec2(w, h))
                {
                    const int mask = (1 << i) | (1 << CURRENT_DIRECT_TAIL);
                    checkerboard = packedcapture[i][0].setup((w + 1)/2, h, 0, mask, false) &&
                                   packedcapture[i][1].setup((w + 1)/2, h, 0, mask, false);
                    if(!checkerboard)
                    {
                        releasepackedcapture(i);
                        failedpackedsize[i] = ivec2(w, h);
                        conoutf(CON_WARN, "Physical %s checkerboard allocation failed. Using the full lighting grid.", i ? "sky" : "direct");
                    }
                    if(checkerboard != waspacked)
                    {
                        cleanupscaledhistory(1 << i);
                        invalidatelightinghistory(1 << i);
                    }
                }
                else checkerboard = false;
                if(!checkerboard && w == vieww && h == viewh)
                {
                    if(buffer.mask) resetscaledlighting(i);
                    continue;
                }
                if(buffer.setup(w, h, 0, 1 << i, false)) signals |= 1 << i;
                else if(changed) conoutf(CON_WARN, "Physical %s lighting could not allocate reduced signals. Using native resolution.",
                                         i ? "sky" : "direct");
            }
            return signals;
        }

        int compactlightingmask(int scaled, int reconstruction)
        {
            if(!scaled || (reconstruction & ~scaled)) return 0;
            // A missing reduced sky estimate can produce a native sky sample in the second target.
            return 1 | (scaled & TEMPORAL_SKY);
        }

        bool directcapturesize(int &width, int &height)
        {
            width = reducedcapture[0].width;
            height = reducedcapture[0].height;
            return packedcapture[0][0].fbo && packedcapture[0][1].fbo;
        }

        const char *lightingresolutionprofile()
        {
            return hasresolutionprofile && physical() ? resolutionprofile : nullptr;
        }

        ICOMMAND(lightingresolutioninfo, "", (),
        {
            if(const char *info = lightingresolutionprofile()) conoutf("%s", info);
            else conoutf("No physical lighting dimensions available");
        });

        static Shader *loadresolutiondebugshader(int samples)
        {
            defformatstring(name, "physicallighting_resolution_debug_%d_%d", int(samples != 0), gdepthformat);
            Shader *debug = generateshader(name, "exec sauerract/config/glsl/lighting/resolutiondebug.cfg; physicallightresolutiondebugshader %s %d",
                                           name, int(samples != 0));
            return debug != nullshader ? debug : nullptr;
        }

        void preloadsignaldebugshaders(int samples, int scaled)
        {
            if(lightingcheckerboarddebug && (scaled & (1 << lightingcheckerboardsignal)) && hwtexunits >= 8)
                loadcheckerboardshader(samples, true);
            if(lightingresolutiondebug && scaled) loadresolutiondebugshader(samples);
        }

        static bool displayresolutiondebug(int samples, const TemporalOutput *history, const GLuint *reconstructed,
                                           int scaled, int checkerboard, int upscale)
        {
            const int signal = lightingresolutiondebug <= 2 ? lightingresolutiondebug - 1 : lightingtemporalsignal;
            if(!(scaled & (1 << signal))) return false;
            Shader *debug = loadresolutiondebugshader(samples);
            if(!debug) return false;
            const SignalBuffers &buffer = reducedcapture[signal];
            const GLuint textures[] = { buffer.textures[signal], reconstructed[signal], signal ? history[signal].sky : history[signal].direct };
            const ScopedSignalTextures binding(GL_TEXTURE_RECTANGLE, 8, 3, textures);
            profiling::Scope timer(profiling::PHYSICAL_SIGNAL_DEBUG);
            debug->set();
            LOCALPARAMI(physicalLightingSize, buffer.width, buffer.height);
            LOCALPARAMI(physicalResolutionDebug, lightingresolutiondebug, textures[2] != 0);
            LOCALPARAMI(physicalUpscaleDebug, (upscale & (1 << signal)) != 0);
            LOCALPARAMI(physicalCheckerboardDebugEstimate, (checkerboard & (1 << signal)) != 0);
            screenquad();
            return true;
        }

        Shader *loaddirectshader(const DirectLayout &layout)
        {
            const int pass = layout.traceshaderpass();
            defformatstring(name, "physicallighting_%d_%d_%d_%d_%d%s%s", layout.mode, layout.depthformat, int(layout.packednormal), pass,
                            int(layout.bluenoise), layout.indirect == 2 ? "_probes" : layout.indirect ? "_baked" : "",
                            layout.rasterparity ? "_parity" : "");
            if(glslversion < 430 || !lightstoragesupported() || !glBindBufferRange_ || !glGetIntegeri_v_ || !glGetInteger64i_v_ ||
               !glBindSampler_ || !glDrawBuffers_)
            {
                conoutf(CON_WARN, "Physical lighting requires OpenGL 4.3 shader storage. Using Legacy lighting.");
                return NULL;
            }
            if(Shader *shader = lookupshaderbyname(name)) return shader;

            GLint blocks, units;
            glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
            glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
            const bool fused = layout.capture == REDUCED_COMPOSE;
            const int resolveunits = layout.capture == TEMPORAL_CAPTURE || fused ? 10 : 8;
            const bool composes = !layout.capture || fused || (layout.capture == TEMPORAL_CAPTURE && layout.mode == RESOLVE);
            const int combinedunits = composes ? RADIANCE_HINT_UNIT + RADIANCE_HINT_TEXTURES : resolveunits;
            const int textureunits = 3 + int(layout.bluenoise) + (composes ? OPAQUE_COMPOSITE_TEXTURES + layout.indirect : 0) +
                                     int(layout.capture == TEMPORAL_CAPTURE || fused);
            if(hwtexunits < textureunits || units < combinedunits ||
               blocks < 4 || (layout.mode != SINGLE && !hasTMS) ||
               ((layout.mode == MASKED_SAMPLES || layout.mode == RESOLVE_MASKED_SIGNALS) && !glSampleMaski_))
            {
                if(!fused) conoutf(CON_WARN, "Physical lighting is unavailable for this GPU or MSAA layout. Using Legacy lighting.");
                return NULL;
            }

            const char *command = "exec sauerract/config/glsl/lighting/common.cfg; physicallightshader %s %d %d 0 0 0 0 0 0 0 0 %d %d %d %d";
            Shader *shader = generateshader(name, command, name, layout.mode, int(layout.packednormal), pass, int(layout.bluenoise),
                                            int(layout.indirect), int(layout.rasterparity));
            if(shader && shader != nullshader) return shader;
            if(!fused) conoutf(CON_WARN, "Physical lighting shader failed to load. Using Legacy lighting.");
            return NULL;
        }

        Shader *loadsamplingdebugshader(const DirectLayout &layout)
        {
            defformatstring(name, "physicallighting_samplingdebug_%d_%d_%d_%d", layout.mode, layout.depthformat, int(layout.packednormal),
                            int(layout.bluenoise));
            Shader *shader = generateshader(name, "physicallightshader %s %d %d 0 0 0 0 0 0 0 0 1 %d",
                                            name, layout.mode, int(layout.packednormal), int(layout.bluenoise));
            return shader != nullshader ? shader : nullptr;
        }

        Shader *loadsignalcompositor(const DirectLayout &layout, int debug)
        {
            const int indirect = debug ? 0 : layout.indirect;
            defformatstring(name, "physicallighting_compose_%d_%d_%d_%d%s", layout.mode, layout.depthformat, int(layout.packednormal),
                            debug, indirect == 2 ? "_probes" : indirect ? "_baked" : "");
            const char *command = "exec sauerract/config/glsl/lighting/common.cfg; physicallightshader %s %d %d 0 0 0 0 0 0 0 0 %d 0 %d";
            Shader *shader = generateshader(name, command, name, layout.mode, int(layout.packednormal), debug ? 2 + debug : 7, int(indirect));
            if(shader && shader != nullshader) return shader;
            return nullptr;
        }

        Shader *loadreducedcompositor(DirectLayout layout, bool hmmreceiver, const VisibilityShader &visibility)
        {
            // Resolved MSAA averages raw signals at uniform pixels and composes each sample at mixed pixels.
            if((layout.mode != SINGLE && layout.mode != MASKED_SAMPLES && layout.mode != PER_SAMPLE) ||
               lightingcheckerboarddebug || lightingresolutiondebug || lightingtraceprofile) return nullptr;
            layout.capture = REDUCED_COMPOSE;
            if(!visibility.shader) return loaddirectshader(layout);
            const VisibilityShader fused = preparevisibilityshader(layout, hmmreceiver, false);
            return fused.coverage == visibility.coverage && fused.skyunit == visibility.skyunit ? fused.shader : nullptr;
        }

        bool shadedirect(const OpaqueInputs &inputs, Shader &shader, const DirectLayout &layout, int samplecount,
                         const VisibilityShader &visibilityshader, Shader *compositor, bool skydebug, bool diagnostic,
                         Shader *temporal, int temporalsignals, Shader *variance, bool variancedebug, Shader *spatial, Shader *spatialdebug,
                         int scaled, Shader *scaledtemporal, Shader *reducedcompose, LightingStatistics statistics)
        {
            const GLenum target = samplecount ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            const bool capture = layout.capture != NO_CAPTURE;
            const GLuint reflections = layout.capture != DEBUG_CAPTURE && !diagnostic ? raytracing::reflectiontexture() : 0;
            const LightStorage storage = lightstorage();
            const ScopedLightBindings bindings(storage);
            const bool fullbrightview = editmode && fullbright;
            const bool sunactive = storage.sunactive && !fullbrightview;
            const VisibilityBindings visibility(visibilityshader);
            const bool usevisibility = visibility.shader != nullptr;
            if(diagnostic && visibilityshader.shader && !usevisibility) return false;
            const bool evaluatesky = skydebug && physicalskysourceactive();
            int checkerboard = 0;
            loopi(2) if((scaled & (1 << i)) && checkerboardshader && packedcapture[i][0].fbo && packedcapture[i][1].fbo)
                checkerboard |= 1 << i;
            if(!diagnostic) beginlightinghistoryframe(checkerboard);
            const int skyunit = usevisibility ? visibilityshader.skyunit : 5;
            const SkyBindings sky(evaluatesky, skyunit, skydebug);
            const profiling::Pass pass = temporal ? profiling::PHYSICAL_TEMPORAL_TRACE :
                                         capture ? profiling::PHYSICAL_SIGNAL_GENERATION : !diagnostic ? profiling::PHYSICAL_LIGHTING :
                                         visibility.mode == 1 ? profiling::PHYSICAL_VISIBILITY_ANY :
                                         visibility.mode == 2 ? profiling::PHYSICAL_VISIBILITY_CLOSEST : profiling::PHYSICAL_LIGHTING_DIAGNOSTIC;

            // A depth texture cannot be sampled while attached to the draw framebuffer.
            if(inputs.depthattached)
            {
                glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, target, 0, 0);
                if(inputs.packedstencil) glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, target, 0, 0);
            }

            baking::BakedLightSignal baked;
            if(!diagnostic && layout.capture != DEBUG_CAPTURE)
            {
                if(layout.indirect) baked = baking::preparebakedsignal(inputs, samplecount);
                gi::renderworlddebug(storage);
            }
            const GLuint bakedtexture = baked.atlas, models = baked.probes;
            const int bakemode = baked.mode;
            const ScopedSignalTextures probebinding(target, probes::SIGNAL_UNIT, models ? 1 : 0, &models);
            const ScopedSignalTextures bakedbinding(GL_TEXTURE_RECTANGLE, BAKED_UNIT, bakedtexture ? 1 : 0, &bakedtexture);
            const bool legacyambient = !diagnostic && layout.capture != DEBUG_CAPTURE && !fullbrightview;
            GLuint hinttextures[RADIANCE_HINT_TEXTURES];
            const int hints = legacyambient ? getradiancehinttextures(hinttextures) : 0;
            const ScopedSignalTextures legacybinding(GL_TEXTURE_3D, LEGACY_SKY_UNIT, legacyambient ? 1 : 0, nullptr);
            const ScopedSignalTextures hintbinding(GL_TEXTURE_3D, RADIANCE_HINT_UNIT, hints ? RADIANCE_HINT_TEXTURES : 0, hinttextures);
            if(legacyambient)
            {
                skylight::binddeferred(hints != 0, LEGACY_SKY_UNIT);
                if(hints) setdirectionallightglobals();
                glActiveTexture_(GL_TEXTURE0);
            }
            vec aoparams(0, 0, 1);
            const GLuint aotexture = diagnostic ? 0 : ambientocclusiontexture(aoparams);
            const ScopedSignalTextures aobinding(GL_TEXTURE_RECTANGLE, AO_UNIT, aotexture ? 1 : 0, &aotexture);

            glActiveTexture_(GL_TEXTURE0);
            glBindTexture(target, inputs.color);
            glActiveTexture_(GL_TEXTURE1);
            glBindTexture(target, inputs.normal);
            const GLuint avatarguide = reflections ? reflectionavatarguide(samplecount != 0) : 0;
            if((inputs.shadowoffset && visibility.shader && !visibility.mode) || avatarguide)
            {
                glActiveTexture_(GL_TEXTURE2);
                glBindTexture(target, avatarguide ? avatarguide : inputs.shadowoffset);
            }
            glActiveTexture_(GL_TEXTURE3);
            glBindTexture(target, inputs.depth);
            if(reflections)
            {
                glActiveTexture_(GL_TEXTURE4);
                glBindTexture(GL_TEXTURE_2D, reflections);
            }
            glActiveTexture_(GL_TEXTURE0);

            const bool measurelocal = visibilityshader.statistics && abs(visibilityshader.localdebug)%20 == 9;
            const bool refined = !fullbrightview && (!diagnostic || measurelocal) && refinelocalgrid(storage, samplecount);
            const int tracegridbase = refined ? storage.refinedgridbase : storage.localgridbase;
            // Shadow rays are traced inside the direct-lighting draws below.
            const profiling::Scope shadowtimer(profiling::RT_SHADOW_TOTAL, usevisibility);
            glDisable(GL_DEPTH_TEST);
            GLint hdrfbo = 0;
            if(capture) glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &hdrfbo);
            if(capture) glDisable(GL_BLEND);
            else
            {
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glEnable(GL_BLEND);
            }

            Shader &traceprogram = usevisibility ? *visibility.shader : shader;
            const bool compact = !reducedcompose && layout.capture == TEMPORAL_CAPTURE && (nativecapture.mask & (1 << CURRENT_DIRECT_TAIL)) == 0;
            const int native = temporalsignals & ~scaled;
            const int upscale = scaled & ((lightingupscale ? TEMPORAL_DIRECT : 0) | (skylightingupscale ? TEMPORAL_SKY : 0));
            const int animated = temporalsignals & (temporalrequests() | (spatial ? spatialrequests() : 0));
            const int sampletiles = (scaled & TEMPORAL_DIRECT) != 0 ? storage.sampletiles : 0;
            const int samplemap = (checkerboard & TEMPORAL_DIRECT) != 0 ? storage.samplemap : 0;
            const bool offsetreceiver = inputs.shadowoffset && usevisibility;
            static uint frame = 0;
            const uint lightingframe = frame++;
            const int samplingframe = int(lightingframe & uint(INT_MAX));
            const int parity = samplingframe & 1;
            const auto reconstruct = [&](Shader &reconstruction, int index, int debug)
            {
                const SignalBuffers &buffer = reducedcapture[index];
                const SignalBuffers &current = packedcapture[index][parity], &previous = packedcapture[index][parity ^ 1];
                const GLuint textures[] = { current.textures[index], previous.textures[index], current.textures[CURRENT_DIRECT_TAIL],
                                            previous.textures[CURRENT_DIRECT_TAIL], buffer.textures[index] };
                const ScopedSignalTextures raw(GL_TEXTURE_RECTANGLE, 5, debug ? 5 : 4, textures);
                drawcheckerboard(reconstruction, index, buffer.width, buffer.height, samplecount, visibility.shader,
                                 offsetreceiver, lightingframe, debug);
            };
            const float sunvisibility = layout.rasterparity && sunactive ? getdirectionallightvisibility() : 1.0f;
            const auto trace = [&](Shader &program, int stream, profiling::Pass drawpass)
            {
                const double firstdraw = shadercompileprofile ? beginshaderfirstdraw(program) : 0;
                {
                    const SamplingBindings sampling(layout.bluenoise ? samplingtexture() : 0, skyunit + 1);
                    program.set();
                    if(layout.indirect) LOCALPARAMI(physicalGIState, bakedtexture != 0, bakemode);
                    LOCALPARAMI(physicalRadianceHintCount, hints);
                    if(layout.indirect == 2) LOCALPARAMI(physicalProbeInput, models != 0);
                    LOCALPARAM(physicalAOParams, aoparams);
                    LOCALPARAMI(physicalLightCounts, fullbrightview ? 0 : storage.staticcount, fullbrightview ? 0 : storage.dynamiccount);
                    LOCALPARAMI(physicalLocalGrid, storage.gridwidth, LOCAL_LIGHT_TILE_SIZE, tracegridbase);
                    if(usevisibility) LOCALPARAMI(physicalSunSlot, sunactive ? storage.sunslot : -1);
                    LOCALPARAMF(physicalMaterialScale, pbrroughnessscale, pbrspecularscale);
                    if(layout.rasterparity)
                    {
                        LOCALPARAMI(physicalLocalAttenuation, localattenuation);
                        LOCALPARAMF(physicalLocalLightScale, locallightscale);
                        LOCALPARAMF(physicalSunVisibility, sunvisibility);
                    }
                    LOCALPARAMI(physicalReflections, reflections ? 1 : 0);
                    LOCALPARAMI(physicalFullbright, fullbrightview);
                    if(temporal)
                    {
                        LOCALPARAMI(physicalDirectReconstruct, ((temporalsignals | scaled) & TEMPORAL_DIRECT) != 0);
                        LOCALPARAMI(physicalReducedStream, stream);
                        LOCALPARAMI(physicalScaledSignals, scaled);
                        LOCALPARAMI(physicalCheckerboardSignals, checkerboard);
                        LOCALPARAMI(physicalCheckerboardParity, parity);
                        if(scaled && !stream) bindupsampleparams(upscale, samplecount);
                        LOCALPARAMI(physicalSampleTiles, sampletiles);
                        LOCALPARAMI(physicalSampleMap, samplemap);
                        if(sampletiles) LOCALPARAMI(physicalDirectSize, reducedcapture[0].width, reducedcapture[0].height);
                        LOCALPARAMI(physicalCompactCapture, !stream && compact);
                        if(stream)
                        {
                            const SignalBuffers &buffer = reducedcapture[stream == TEMPORAL_DIRECT ? 0 : 1];
                            LOCALPARAMI(physicalLightingSize, buffer.width, buffer.height);
                        }
                    }
                    if(layout.mode == RESOLVE) LOCALPARAMI(physicalSamples, samplecount);
                    sampling.bind(animated, samplingframe);
                    if(usevisibility) visibility.bind(program);
                    if(usevisibility && evaluatesky)
                    {
                        vec lo, hi;
                        raytracing::scenebounds(lo, hi);
                        LOCALPARAM(physicalSceneMin, lo);
                        LOCALPARAM(physicalSceneMax, hi);
                    }
                    if(skydebug) sky.bind();
                    const auto draw = [&](profiling::Pass measured)
                    {
                        profiling::Scope timer(measured);
                        if(stream) screenquad();
                        else drawopaquesamples(layout, samplecount);
                    };
                    if(temporal)
                    {
                        if(lightingtraceprofile && profiling::recordingframe)
                        {
                            const auto probe = [&](int mode, profiling::Pass measured)
                            {
                                if(lightingtraceprofile != mode && lightingtraceprofile != 5) return;
                                LOCALPARAMI(physicalTraceProbe, mode);
                                draw(measured);
                            };
                            if(stream)
                            {
                                if(stream == TEMPORAL_DIRECT && sampletiles)
                                {
                                    probe(1, profiling::PHYSICAL_REDUCED_DIFFUSE_PROBE);
                                    probe(2, profiling::PHYSICAL_REDUCED_SPECULAR_PROBE);
                                }
                                probe(4, stream == TEMPORAL_DIRECT ? profiling::PHYSICAL_DIRECT_GUIDE_PROBE : profiling::PHYSICAL_SKY_GUIDE_PROBE);
                            }
                            else
                            {
                                if(samplemap) probe(2, profiling::PHYSICAL_CHECKERBOARD_FALLBACK_PROBE);
                                else if(!sampletiles)
                                {
                                    if(!(checkerboard & TEMPORAL_DIRECT)) probe(1, profiling::PHYSICAL_DIFFUSE_PROBE);
                                    probe(2, profiling::PHYSICAL_SPECULAR_PROBE);
                                }
                            }
                        }
                        LOCALPARAMI(physicalTraceProbe, 0);
                    }
                    draw(drawpass);
                }
                if(firstdraw) endshaderfirstdraw(program, firstdraw);
            };

            TemporalOutput histories[2];
            SpatialOutput filters[2];
            GLuint reconstructed[2] = {};
            GLint viewport[4];
            if(scaled)
            {
                glGetIntegerv(GL_VIEWPORT, viewport);
                const bool scissor = glIsEnabled(GL_SCISSOR_TEST) != GL_FALSE;
                if(scissor) glDisable(GL_SCISSOR_TEST);
                loopi(2) if(scaled & (1 << i))
                {
                    const int stream = 1 << i;
                    const SignalBuffers &buffer = reducedcapture[i];
                    const bool packed = (checkerboard & stream) != 0;
                    const SignalBuffers &raw = packed ? packedcapture[i][parity] : buffer;
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, raw.fbo);
                    glViewport(0, 0, raw.width, raw.height);
                    if(packed)
                    {
                        trace(traceprogram, stream, i ? profiling::PHYSICAL_SKY_CHECKERBOARD_TRACE :
                              samplemap ? profiling::PHYSICAL_DIRECT_CHECKERBOARD_SHARED : profiling::PHYSICAL_DIRECT_CHECKERBOARD_TRACE);
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, buffer.fbo);
                        glViewport(0, 0, buffer.width, buffer.height);
                        reconstruct(*checkerboardshader, i, 0);
                    }
                    else trace(traceprogram, stream, i ? profiling::PHYSICAL_SKY_REDUCED_TRACE :
                               sampletiles ? profiling::PHYSICAL_REDUCED_SHARED : profiling::PHYSICAL_DIRECT_REDUCED_TRACE);
                    if(!i && sampletiles) glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);

                    if(scaledtemporal && (temporalsignals & stream))
                    {
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, hdrfbo);
                        const ScopedSignalTextures raw(GL_TEXTURE_RECTANGLE, 5, SIGNAL_COUNT, buffer.textures);
                        histories[i] = reconstructlighting(*scaledtemporal, variance, spatial, samplecount, stream, visibility.shader,
                                                           offsetreceiver, statistics, filters[i], buffer.width, buffer.height, stream);
                    }
                    else cleanupscaledhistory(stream);

                    const GLuint history = i ? histories[i].sky : histories[i].direct;
                    reconstructed[i] = filters[i].radiance[i] ? filters[i].radiance[i] : history ? history : buffer.textures[i];
                }
                if(scissor) glEnable(GL_SCISSOR_TEST);
                glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            }

            if(reducedcompose)
            {
                retainnativehistory(native);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, hdrfbo);
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glEnable(GL_BLEND);
            }
            else if(capture) glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, nativecapture.fbo);
            {
                const int resolvetextures = scaled ? 1 : 0;
                const ScopedSignalTextures resolve(GL_TEXTURE_RECTANGLE, skyunit + 3, resolvetextures, reconstructed);
                const bool currentonly = (scaled & TEMPORAL_DIRECT) != 0;
                const profiling::Pass nativepass = samplemap ?
                                                    (currentonly ? profiling::PHYSICAL_NATIVE_MATERIAL : profiling::PHYSICAL_NATIVE_MATERIAL_SKY) :
                                                    (checkerboard & TEMPORAL_DIRECT) ?
                                                    (currentonly ? profiling::PHYSICAL_NATIVE_SPECULAR : profiling::PHYSICAL_NATIVE_SPECULAR_SKY) :
                                                    !currentonly ? pass : sampletiles ? profiling::PHYSICAL_NATIVE_MATERIAL :
                                                    profiling::PHYSICAL_NATIVE_CURRENT;
                trace(reducedcompose ? *reducedcompose : traceprogram, 0, nativepass);
            }

            if(capture && !reducedcompose)
            {
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, hdrfbo);
                const GLenum signaltarget = layout.capturesamples(samplecount) ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
                const ScopedSignalTextures signals(signaltarget, 5, SIGNAL_COUNT, nativecapture.textures);
                TemporalOutput history;
                SpatialOutput filtered;
                if(temporal)
                {
                    retainnativehistory(native);
                    if(native)
                        history = reconstructlighting(*temporal, variance, spatial, samplecount, native, visibility.shader, offsetreceiver,
                                                      statistics, filtered);
                }
                else invalidatelightinghistory();
                const bool debug = temporal && (spatialdebug || variancedebug || lightingtemporaldebug);
                const int selected = spatialdebug ? lightingspatialsignal : lightingtemporalsignal;
                if(debug && (scaled & (1 << selected)))
                {
                    history = histories[selected];
                    filtered = filters[selected];
                }
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glEnable(GL_BLEND);
                const bool showcheckerboard = lightingcheckerboarddebug && (checkerboard & (1 << lightingcheckerboardsignal)) && hwtexunits >= 8;
                Shader *checkerboarddebug = showcheckerboard ? loadcheckerboardshader(samplecount, true) : nullptr;
                if(checkerboarddebug) reconstruct(*checkerboarddebug, lightingcheckerboardsignal, lightingcheckerboarddebug);
                else if(!scaled || !lightingresolutiondebug ||
                        !displayresolutiondebug(samplecount, histories, reconstructed, scaled, checkerboard, upscale))
                    displaysignals(*compositor, layout, samplecount, temporal != nullptr, variancedebug, history, filtered, spatialdebug != nullptr,
                                   reflections, scaled, upscale, compact, reconstructed, bakedtexture, bakemode, aoparams, models != 0, hints);
            }
            else if(!reducedcompose) invalidatelightinghistory();
            loopi(2) if(checkerboard & (1 << i)) finishcheckerboard(i, lightingframe);

            if(!diagnostic)
            {
                const int dw = scaled & TEMPORAL_DIRECT ? reducedcapture[0].width : vieww;
                const int dh = scaled & TEMPORAL_DIRECT ? reducedcapture[0].height : viewh;
                const int sw = !evaluatesky ? 0 : scaled & TEMPORAL_SKY ? reducedcapture[1].width : vieww;
                const int sh = !evaluatesky ? 0 : scaled & TEMPORAL_SKY ? reducedcapture[1].height : viewh;
                const bool directpacked = (checkerboard & TEMPORAL_DIRECT) != 0, skypacked = (checkerboard & TEMPORAL_SKY) != 0;
                const uint64_t dp = uint64_t(dw)*dh, sp = uint64_t(sw)*sh;
                const char *specular = samplemap ? (storage.previoussampletiles ? "checkerboard direct grid" : "checkerboard direct grid (current)") :
                                       sampletiles ? "direct grid" : "native";
                formatstring(resolutionprofile,
                             "Direct %d x %d (%llu px; grid %d x %d) | Sky %d x %d (%llu px; grid %d x %d) | "
                             "Parity %d | Specular: %s | Material %d x %d",
                             directpacked ? (dw + 1)/2 : dw, dh, static_cast<unsigned long long>(directpacked ? (dp + 1 - parity)/2 : dp),
                             dw, dh, skypacked ? (sw + 1)/2 : sw, sh, static_cast<unsigned long long>(skypacked ? (sp + 1 - parity)/2 : sp),
                             sw, sh, parity, specular, vieww, viewh);
                hasresolutionprofile = true;
            }
            glDisable(GL_BLEND);
            glEnable(GL_DEPTH_TEST);

            if(inputs.depthattached)
            {
                glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, target, inputs.depth, 0);
                if(inputs.packedstencil) glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, target, inputs.depth, 0);
            }
            return true;
        }
    }
}
