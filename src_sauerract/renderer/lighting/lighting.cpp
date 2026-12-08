#include "../../engine/engine.h"
#include "../hdr.h"
#include "../raytracing/raytracing.h"
#include "lighting.h"

extern int tqaaframe;

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            bool mapready, requested, active;
            DirectLayout layout, shadinglayout;
            VisibilityShader visibilityshader, diagnosticshader;
            Shader *directshader, *signaldisplay;
            int samplecount;
            Uint64 initializationstart;

            bool needsvisibility()
            {
                if(editmode && fullbright) return false;
                GPULight sun;
                if(mapsun(sun) && (sun.metadata[2] & ENABLED)) return true;
                if(!lightingpoint && !lightingspot && !lightingarea) return false;

                const vector<extentity *> &lights = entities::getents();
                loopv(lights)
                {
                    const extentity &light = *lights[i];
                    if(!(lightingpoint && mappoint(light)) && !(lightingspot && mapspot(light)) && !(lightingarea && maparea(light))) continue;
                    if(light.attr1 <= 0 || !(light.attr2 || light.attr3 || light.attr4 || light.secondary.radius > 0))
                        continue;
                    if(light.shadow.enabled > 0 || (light.shadow.enabled < 0 && !(light.attr5 & L_NOSHADOW))) return true;
                }
                return false;
            }

            void selectphysical(bool enabled)
            {
                if(enabled == active) return;
                active = enabled;
                // Both histories contain contributions from the previously selected backend.
                tqaaframe = 0;
                reseteyeadaptation();
            }

            void resetphysical()
            {
                selectphysical(false);
                cleanupvisibility();
                cleanupsky();
                cleanupsignals();
                releaselightstorage();
                visibilityshader = {};
                diagnosticshader = {};
                signaldisplay = nullptr;
            }
        }

        VARFP(lighting, 0, 0, 1, { if(!lighting) { requested = false; resetphysical(); } });
        VARF(lightingdebug, 0, 0, 3, if(!lightingdebug) cleanupsignals());

        void maploaded()
        {
            mapready = true;
        }

        void mapunloaded()
        {
            mapready = false;
            requested = false;
            resetphysical();
            clearmaplights();
        }

        void beginview(int samples, bool preserve, bool hmmreceiver)
        {
            if(!lighting || !mapready)
            {
                if(requested)
                {
                    requested = false;
                    resetphysical();
                }
                return;
            }

            layout = { !samples ? SINGLE : !preserve ? RESOLVE : hasMSS ? PER_SAMPLE : MASKED_SAMPLES,
                       gdepthformat, usepacknorm(), false, glslversion >= 430 && samplingtexture() != 0 };
            signaldisplay = lightingdebug && glslversion >= 430 && maxdrawbufs >= 3 ? loadsignalcompositor(layout, lightingdebug) : nullptr;
            const bool capture = signaldisplay && setupsignals(samples);
            DirectLayout shading = layout;
            shading.signals = capture;
            if(capture && shading.mode == RESOLVE) shading.mode = hasMSS ? RESOLVE_PER_SAMPLE_SIGNALS : RESOLVE_MASKED_SIGNALS;
            if(!requested || !(shadinglayout == shading))
            {
                initializationstart = shadercompileprofile ? SDL_GetPerformanceCounter() : 0;
                shadinglayout = shading;
                directshader = loaddirectshader(shadinglayout);
            }
            requested = true;
            samplecount = samples;
            const bool resources = directshader != nullptr;
            updatevisibility(resources);
            visibilityshader = {};
            diagnosticshader = {};
            if(!resources)
            {
                selectphysical(false);
                return;
            }
            const bool shadows = needsvisibility();
            const bool skyvisibility = skyvisibilityrequested() && (raytracing::ready() || raytracing::scenepending());
            visibilityshader = preparevisibilityshader(shadinglayout, hmmreceiver, false);
            // Choose the backend before G-buffer and atlas work. Legacy keeps its shadows while RT is queued.
            if(((shadows || skyvisibility) && !visibilityshader.shader) || visibilityshader.pending)
            {
                selectphysical(false);
                return;
            }
            if(!lightingdebug)
                diagnosticshader = skytracedebug() ? preparevisibilityshader(layout, hmmreceiver, false, true) :
                                   preparevisibilityshader(layout, hmmreceiver, true);
            selectphysical(true);
            if(initializationstart)
            {
                double elapsed = 1000.0*(SDL_GetPerformanceCounter() - initializationstart)/SDL_GetPerformanceFrequency();
                logoutf("Physical lighting initialization %.3f ms", elapsed);
                initializationstart = 0;
            }
        }

        bool physical()
        {
            return active && !drawtex;
        }

        void updatelights()
        {
            if(!physical() || synclightstorage()) return;
            directshader = NULL;
            resetphysical();
        }

        void shadeopaque(const OpaqueInputs &inputs)
        {
            if(!lightingdebug)
            {
                if(lightingskydebug && (!skytracedebug() || !visibilityshader.shader))
                {
                    if(Shader *debug = loadskydebugshader(layout))
                    {
                        shadedirect(inputs, *debug, layout, samplecount, {}, nullptr, true, true);
                        return;
                    }
                }
                const int localmode = abs(diagnosticshader.localdebug)%20;
                if(lightingsamplingdebug && !diagnosticshader.mode && !diagnosticshader.skydebug && localmode != 1 && localmode != 2)
                {
                    if(Shader *debug = loadsamplingdebugshader(layout))
                    {
                        shadedirect(inputs, *debug, layout, samplecount, {}, nullptr, false, true);
                        return;
                    }
                }
                if(diagnosticshader.shader &&
                   shadedirect(inputs, *diagnosticshader.shader, layout, samplecount, diagnosticshader, nullptr, diagnosticshader.skydebug, true))
                    return;
            }
            shadedirect(inputs, *directshader, shadinglayout, samplecount, visibilityshader, signaldisplay);
        }

        void cleanup()
        {
            // Standard shader programs are destroyed by the renderer's shader manager.
            directshader = NULL;
            requested = false;
            resetphysical();
        }
    }
}
