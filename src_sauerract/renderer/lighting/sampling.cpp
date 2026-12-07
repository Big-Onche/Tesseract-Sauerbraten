#include "../../engine/engine.h"
#include "../raytracing/raytracing.h"
#include "lighting.h"

namespace renderer
{
    namespace lighting
    {
        VARP(lightingsamples, 1, 1, 64);
        VARP(lightingseed, 0, 0, INT_MAX);
        VAR(lightingsamplingframe, -1, -1, INT_MAX);
        VAR(lightingsamplingdebug, 0, 0, 6);
        VAR(lightingsamplinglight, -1, 0, INT_MAX);
        VAR(lightingsamplingindex, 0, 0, 63);

        void bindsamplingparams()
        {
            static uint32_t frame = 0;
            const int currentframe = int(frame++ & uint32_t(INT_MAX));
            const int statics = raytracing::WORLD | raytracing::STATIC_MODEL;
            const int all = statics | raytracing::DYNAMIC | raytracing::CHARACTER | raytracing::RAGDOLL | raytracing::BOUNCER;
            LOCALPARAMI(physicalSampling, lightingsamples, lightingsamplingdebug, lightingsamplinglight, lightingsamplingindex);
            LOCALPARAMI(physicalSequence, lightingsamplingframe >= 0 ? lightingsamplingframe : currentframe, lightingseed);
            LOCALPARAMI(physicalVisibilityMasks, statics, all);
            LOCALPARAMF(physicalSceneLimit, float(worldsize)*2.0f);
        }
    }
}
