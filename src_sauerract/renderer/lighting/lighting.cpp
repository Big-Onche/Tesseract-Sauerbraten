#include "../../engine/engine.h"
#include "../hdr.h"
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
            Shader *directshader;
            int samplecount;

            void selectphysical(bool enabled)
            {
                if(enabled == active) return;
                active = enabled;
                if(!enabled)
                {
                    cleanupvisibility();
                    releaselightstorage();
                }
                // Both histories contain contributions from the previously selected backend.
                tqaaframe = 0;
                reseteyeadaptation();
            }
        }

        VARFP(lighting, 0, 0, 1, { if(!lighting) { requested = false; selectphysical(false); } });

        void maploaded()
        {
            mapready = true;
        }

        void mapunloaded()
        {
            mapready = false;
            requested = false;
            selectphysical(false);
            clearmaplights();
        }

        void beginview(int samples, bool preserve)
        {
            if(!lighting || !mapready)
            {
                requested = false;
                selectphysical(false);
                return;
            }

            const DirectLayout next = { !samples ? SINGLE : !preserve ? RESOLVE : hasMSS ? PER_SAMPLE : MASKED_SAMPLES,
                                        gdepthformat, usepacknorm() };
            if(!requested || !(layout == next))
            {
                layout = next;
                directshader = loaddirectshader(layout);
            }
            requested = true;
            samplecount = samples;
            selectphysical(directshader != NULL);
            updatevisibility(active);
        }

        bool physical()
        {
            return active && !drawtex;
        }

        void updatelights()
        {
            if(!physical() || synclightstorage()) return;
            directshader = NULL;
            selectphysical(false);
        }

        void shadeopaque(const OpaqueInputs &inputs)
        {
            shadedirect(inputs, *directshader, layout, samplecount);
        }

        void cleanup()
        {
            // Standard shader programs are destroyed by the renderer's shader manager.
            directshader = NULL;
            requested = false;
            selectphysical(false);
        }
    }
}
