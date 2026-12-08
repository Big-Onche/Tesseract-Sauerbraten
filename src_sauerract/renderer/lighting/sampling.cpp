#include "../../engine/engine.h"
#include "../raytracing/raytracing.h"
#include "lighting.h"

namespace renderer
{
    namespace lighting
    {
        VARFP(lightingbluenoise, 0, 1, 1, invalidatelightinghistory());
        VARFP(lightinganimatesamples, 0, 0, 1, invalidatelightinghistory());
        VARFP(lightingsamples, 1, 1, 64, invalidatelightinghistory(TEMPORAL_DIRECT));
        VARFP(lightingseed, 0, 0, INT_MAX, invalidatelightinghistory());
        VARF(lightingsamplingframe, -1, -1, INT_MAX, invalidatelightinghistory());
        VAR(lightingsamplingdebug, 0, 0, 6);
        VAR(lightingsamplinglight, -1, 0, INT_MAX);
        VAR(lightingsamplingindex, 0, 0, 63);

        unsigned int samplingtexture()
        {
            return lightingbluenoise ? raytracing::candelabluenoisetexture() : 0;
        }

        SamplingBindings::SamplingBindings(unsigned int noise, int textureunit)
            : unit(noise ? textureunit : -1)
        {
            if(unit < 0) return;
            glActiveTexture_(GL_TEXTURE0 + unit);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
            glGetIntegeri_v_(GL_SAMPLER_BINDING, unit, &sampler);
            glBindSampler_(unit, 0);
            glBindTexture(GL_TEXTURE_2D, noise);
            glActiveTexture_(GL_TEXTURE0);
        }

        SamplingBindings::~SamplingBindings()
        {
            if(unit < 0) return;
            glActiveTexture_(GL_TEXTURE0 + unit);
            glBindTexture(GL_TEXTURE_2D, texture);
            glBindSampler_(unit, sampler);
            glActiveTexture_(GL_TEXTURE0);
        }

        void SamplingBindings::bind(int temporalsignals) const
        {
            static uint32_t frame = 0;
            const int currentframe = int(frame++ & uint32_t(INT_MAX));
            const int statics = raytracing::WORLD | raytracing::STATIC_MODEL;
            const int all = statics | raytracing::DYNAMIC | raytracing::CHARACTER | raytracing::RAGDOLL | raytracing::BOUNCER;
            LOCALPARAMI(physicalSampling, lightingsamples, lightingsamplingdebug, lightingsamplinglight, lightingsamplingindex);
            const int rawframe = lightingsamplingframe >= 0 ? lightingsamplingframe : lightinganimatesamples ? currentframe : 0;
            const int temporalframe = lightingsamplingframe >= 0 ? lightingsamplingframe : currentframe;
            LOCALPARAMI(physicalSequence, temporalsignals & TEMPORAL_DIRECT ? temporalframe : rawframe, lightingseed,
                        temporalsignals & TEMPORAL_SKY ? temporalframe : rawframe);
            LOCALPARAMI(physicalVisibilityMasks, statics, all);
            LOCALPARAMF(physicalSceneLimit, float(worldsize)*2.0f);
        }
    }
}
