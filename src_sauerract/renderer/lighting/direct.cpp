#include "../../engine/engine.h"
#include "../profiler.h"
#include "../raytracing/raytracing.h"
#include "../renderer.h"
#include "lighting.h"

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            enum { SIGNAL_COUNT = 3, CURRENT_DIRECT_TAIL = 2 };
            const GLenum signalattachments[SIGNAL_COUNT] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
            GLuint signalfbo, signaltextures[SIGNAL_COUNT];
            int signalwidth, signalheight, signalsamples;
            bool signalsplit;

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
                GLint textures[SIGNAL_COUNT], samplers[SIGNAL_COUNT];

                ScopedSignalTextures(GLenum target, int first, int count, const GLuint *signals) : target(target), first(first), count(count)
                {
                    const GLenum binding = target == GL_TEXTURE_RECTANGLE ? GL_TEXTURE_BINDING_RECTANGLE : GL_TEXTURE_BINDING_2D_MULTISAMPLE;
                    loopi(count)
                    {
                        glActiveTexture_(GL_TEXTURE0 + first + i);
                        glGetIntegerv(binding, &textures[i]);
                        glGetIntegeri_v_(GL_SAMPLER_BINDING, first + i, &samplers[i]);
                        glBindSampler_(first + i, 0);
                        glBindTexture(target, signals[i]);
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

            void displaysignals(Shader &program, DirectLayout layout, int samplecount, bool temporal, bool statistics,
                                const TemporalOutput &history, const SpatialOutput &filtered, bool spatialdebug, GLuint reflections)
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
                    const ScopedSignalTextures binding(GL_TEXTURE_RECTANGLE, 8, debug ? 3 : temporal ? 2 : 0, results);
                    profiling::Scope timer(temporal ? profiling::PHYSICAL_TEMPORAL_COMPOSITE : profiling::PHYSICAL_SIGNAL_DEBUG);
                    program.set();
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
                        const bool available = results[0] && results[1] && results[2];
                        const int channel = signal == 1 && history.moments[0] ? 1 : 0;
                        LOCALPARAMI(physicalVarianceDebug, lightingvariancedebug, available, channel);
                    }
                    else if(temporal)
                    {
                        LOCALPARAMI(physicalTemporalSignals, (history.direct ? TEMPORAL_DIRECT : 0) | (history.sky ? TEMPORAL_SKY : 0));
                        if(!debug) LOCALPARAMI(physicalSpatialSignals, filtered.signals);
                        LOCALPARAMF(physicalMaterialScale, pbrroughnessscale, pbrspecularscale);
                        LOCALPARAMI(physicalReflections, reflections ? 1 : 0);
                        LOCALPARAMI(physicalFullbright, editmode && fullbright);
                        if(lightingtemporaldebug)
                            LOCALPARAMI(physicalTemporalDebug, lightingtemporaldebug, lightingtemporalsignal, lightingtemporalreason);
                    }
                    if(debug) screenquad();
                    else drawopaquesamples(layout, samplecount);
                }
                if(firstdraw) endshaderfirstdraw(program, firstdraw);
            }
        }

        void cleanupsignals()
        {
            if(signalfbo)
            {
                glDeleteFramebuffers_(1, &signalfbo);
                glDeleteTextures(SIGNAL_COUNT, signaltextures);
            }
            signalfbo = 0;
            memset(signaltextures, 0, sizeof(signaltextures));
            signalwidth = signalheight = signalsamples = 0;
        }

        bool setupsignals(int samples, bool split)
        {
            if(!glDrawBuffers_ || (samples && !glTexImage2DMultisample_)) return false;
            if(signalwidth == vieww && signalheight == viewh && signalsamples == samples && signalsplit == split) return signalfbo != 0;
            cleanupsignals();
            signalwidth = vieww;
            signalheight = viewh;
            signalsamples = samples;
            signalsplit = split;

            const GLenum target = samples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            GLint previousfbo, previoustexture;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousfbo);
            glGetIntegerv(samples ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_RECTANGLE, &previoustexture);
            glGenFramebuffers_(1, &signalfbo);
            if(!signalfbo) return false;
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, signalfbo);
            loopi(SIGNAL_COUNT)
            {
                glGenTextures(1, &signaltextures[i]);
                glBindTexture(target, signaltextures[i]);
                // Raw, unscaled HDR can exceed the range of half floats before fog and the final HDR clamp.
                const bool tail = !split && i == CURRENT_DIRECT_TAIL;
                const GLenum format = tail ? GL_RG32F : GL_RGBA32F;
                if(samples) glTexImage2DMultisample_(target, samples, format, signalwidth, signalheight, GL_TRUE);
                else
                {
                    glTexImage2D(target, 0, format, signalwidth, signalheight, 0, tail ? GL_RG : GL_RGBA, GL_FLOAT, nullptr);
                    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                }
                glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, signalattachments[i], target, signaltextures[i], 0);
            }
            glDrawBuffers_(SIGNAL_COUNT, signalattachments);
            GLint allocatedsamples = 0;
            if(samples) glGetTexLevelParameteriv(target, 0, GL_TEXTURE_SAMPLES, &allocatedsamples);
            const bool complete = allocatedsamples == samples && glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
            glBindTexture(target, previoustexture);
            if(complete) return true;

            glDeleteFramebuffers_(1, &signalfbo);
            glDeleteTextures(SIGNAL_COUNT, signaltextures);
            signalfbo = 0;
            memset(signaltextures, 0, sizeof(signaltextures));
            conoutf(CON_WARN, "Physical lighting could not allocate its lighting signals. Using the fused lighting pass.");
            return false;
        }

        Shader *loaddirectshader(const DirectLayout &layout)
        {
            if(glslversion < 430 || !lightstoragesupported() || !glBindBufferRange_ || !glGetIntegeri_v_ || !glGetInteger64i_v_ ||
               !glBindSampler_ || !glDrawBuffers_)
            {
                conoutf(CON_WARN, "Physical lighting requires OpenGL 4.3 shader storage. Using Legacy lighting.");
                return NULL;
            }
            GLint blocks, units;
            glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
            glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
            if(hwtexunits < max(layout.capture ? 8 : 0, 6 + int(layout.bluenoise)) || units < 8 ||
               blocks < 4 || (layout.mode != SINGLE && !hasTMS) ||
               ((layout.mode == MASKED_SAMPLES || layout.mode == RESOLVE_MASKED_SIGNALS) && !glSampleMaski_))
            {
                conoutf(CON_WARN, "Physical lighting is unavailable for this GPU or MSAA layout. Using Legacy lighting.");
                return NULL;
            }

            const int pass = layout.traceshaderpass();
            defformatstring(name, "physicallighting_%d_%d_%d_%d_%d", layout.mode, layout.depthformat, int(layout.packednormal), pass,
                            int(layout.bluenoise));
            const char *command = "exec sauerract/config/glsl/lighting/common.cfg; physicallightshader %s %d %d 0 0 0 0 0 0 0 0 %d %d";
            Shader *shader = generateshader(name, command, name, layout.mode, int(layout.packednormal), pass, int(layout.bluenoise));
            if(shader && shader != nullshader) return shader;
            conoutf(CON_WARN, "Physical lighting shader failed to load. Using Legacy lighting.");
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
            defformatstring(name, "physicallighting_compose_%d_%d_%d_%d", layout.mode, layout.depthformat, int(layout.packednormal), debug);
            const char *command = "exec sauerract/config/glsl/lighting/common.cfg; physicallightshader %s %d %d 0 0 0 0 0 0 0 0 %d 0";
            Shader *shader = generateshader(name, command, name, layout.mode, int(layout.packednormal), debug ? 2 + debug : 7);
            if(shader && shader != nullshader) return shader;
            return nullptr;
        }

        bool shadedirect(const OpaqueInputs &inputs, Shader &shader, const DirectLayout &layout, int samplecount,
                         const VisibilityShader &visibilityshader, Shader *compositor, bool skydebug, bool diagnostic,
                         Shader *temporal, int temporalsignals, Shader *variance, bool variancedebug, Shader *spatial, Shader *spatialdebug)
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
            const bool evaluatesky = skyactive() && (!diagnostic || skydebug);
            if(!evaluatesky) temporalsignals &= ~TEMPORAL_SKY;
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

            glActiveTexture_(GL_TEXTURE0);
            glBindTexture(target, inputs.color);
            glActiveTexture_(GL_TEXTURE1);
            glBindTexture(target, inputs.normal);
            if(inputs.shadowoffset && visibility.shader && !visibility.mode)
            {
                glActiveTexture_(GL_TEXTURE2);
                glBindTexture(target, inputs.shadowoffset);
            }
            glActiveTexture_(GL_TEXTURE3);
            glBindTexture(target, inputs.depth);
            if(reflections)
            {
                glActiveTexture_(GL_TEXTURE4);
                glBindTexture(GL_TEXTURE_2D, reflections);
            }
            glActiveTexture_(GL_TEXTURE0);

            glDisable(GL_DEPTH_TEST);
            GLint hdrfbo = 0;
            if(capture)
            {
                glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &hdrfbo);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, signalfbo);
                glDisable(GL_BLEND);
            }
            else
            {
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glEnable(GL_BLEND);
            }
            Shader &program = usevisibility ? *visibility.shader : shader;
            const double firstdraw = shadercompileprofile ? beginshaderfirstdraw(program) : 0;
            {
                const SamplingBindings sampling(layout.bluenoise ? samplingtexture() : 0, skyunit + 1);
                program.set();
                LOCALPARAMI(physicalLightCounts, fullbrightview ? 0 : storage.staticcount, fullbrightview ? 0 : storage.dynamiccount);
                LOCALPARAMI(physicalLocalGrid, storage.gridwidth, LOCAL_LIGHT_TILE_SIZE);
                if(usevisibility) LOCALPARAMI(physicalSunSlot, sunactive ? storage.sunslot : -1);
                LOCALPARAMF(physicalMaterialScale, pbrroughnessscale, pbrspecularscale);
                LOCALPARAMI(physicalReflections, reflections ? 1 : 0);
                LOCALPARAMI(physicalFullbright, fullbrightview);
                if(temporal) LOCALPARAMI(physicalDirectReconstruct, (temporalsignals & TEMPORAL_DIRECT) != 0);
                sampling.bind(temporalsignals & (temporalrequests() | (spatial ? spatialrequests() : 0)));
                if(usevisibility) visibility.bind();
                if(usevisibility && evaluatesky)
                {
                    vec lo, hi;
                    raytracing::scenebounds(lo, hi);
                    LOCALPARAM(physicalSceneMin, lo);
                    LOCALPARAM(physicalSceneMax, hi);
                }
                if(!diagnostic || skydebug) sky.bind();
                profiling::Scope timer(pass);
                drawopaquesamples(layout, samplecount);
            }
            if(firstdraw) endshaderfirstdraw(program, firstdraw);

            if(capture)
            {
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, hdrfbo);
                const GLenum signaltarget = layout.capturesamples(samplecount) ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
                const ScopedSignalTextures signals(signaltarget, 5, SIGNAL_COUNT, signaltextures);
                TemporalOutput history;
                SpatialOutput filtered;
                if(temporal && temporalsignals)
                    history = reconstructlighting(*temporal, variance, spatial, samplecount, temporalsignals, visibility.shader,
                                                  inputs.shadowoffset && usevisibility, filtered);
                else invalidatelightinghistory();
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glEnable(GL_BLEND);
                displaysignals(*compositor, layout, samplecount, temporal != nullptr, variancedebug, history, filtered, spatialdebug != nullptr,
                               reflections);
            }
            else invalidatelightinghistory();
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
