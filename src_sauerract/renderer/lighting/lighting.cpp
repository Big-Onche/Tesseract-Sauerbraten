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
            DirectLayout layout;
            VisibilityShader visibilityshader;
            Shader *directshader;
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
                releaselightstorage();
                visibilityshader = {};
            }
        }

        VARFP(lighting, 0, 0, 1, { if(!lighting) { requested = false; resetphysical(); } });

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

            const DirectLayout next = { !samples ? SINGLE : !preserve ? RESOLVE : hasMSS ? PER_SAMPLE : MASKED_SAMPLES,
                                        gdepthformat, usepacknorm() };
            if(!requested || !(layout == next))
            {
                initializationstart = shadercompileprofile ? SDL_GetPerformanceCounter() : 0;
                layout = next;
                directshader = loaddirectshader(layout);
            }
            requested = true;
            samplecount = samples;
            updatevisibility(directshader != NULL);
            visibilityshader = {};
            if(!directshader)
            {
                selectphysical(false);
                return;
            }
            const bool shadows = needsvisibility();
            const bool skyvisibility = skyvisibilityrequested() && (raytracing::ready() || raytracing::scenepending());
            visibilityshader = preparevisibilityshader(layout, hmmreceiver, false);
            // Choose the backend before G-buffer and atlas work. Legacy keeps its shadows while RT is queued.
            if(((shadows || skyvisibility) && !visibilityshader.shader) || visibilityshader.pending)
            {
                selectphysical(false);
                return;
            }
            const VisibilityShader diagnostic = skytracedebug() ? preparevisibilityshader(layout, hmmreceiver, false, true) :
                                                preparevisibilityshader(layout, hmmreceiver, true);
            if(diagnostic.shader) visibilityshader = diagnostic;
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
            shadedirect(inputs, *directshader, layout, samplecount, visibilityshader);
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
