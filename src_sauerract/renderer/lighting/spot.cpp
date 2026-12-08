#include "../../engine/engine.h"
#include "lighting.h"

namespace renderer
{
    namespace lighting
    {
        VARFP(lightingspot, 0, 1, 1, invalidatelightinghistory(TEMPORAL_DIRECT));
        FVARFP(lightingspotemissionradius, 0, 0, 4096, maplightschanged());
        VAR(lightingspotdebug, 0, 0, 10);

        bool mapspot(const extentity &light)
        {
            return light.type == ET_LIGHT && light.attached && light.attached->type == ET_SPOTLIGHT;
        }

        float spotemissionradius(const extentity &light)
        {
            const float radius = light.emitter.type == LIGHT_DISK ? light.emitter.radius : lightingspotemissionradius;
            return radius > 0 ? max(radius, 1e-6f) : 0;
        }

        void setspotcone(GPULight &light, const vec &axis, int degrees)
        {
            const vec direction = axis.squaredlen() > 1e-12f ? vec(axis).normalize() : vec(0, 0, 1);
            const float angle = clamp(degrees, 1, 89)*RAD;
            light.directionOuter[0] = direction.x;
            light.directionOuter[1] = direction.y;
            light.directionOuter[2] = direction.z;
            light.directionOuter[3] = cosf(angle);
            light.shapeInner[3] = cosf(0.8f*angle);
            light.metadata[2] |= CONE;
        }

        void tightenspotbounds(const GPULight &light, vec &center, float &range)
        {
            // Bound the sector swept by the aperture. A sample is at most r from the center, so its distance to
            // a receiver inside the influence sphere is at most R+r. Expand the sector's sphere by another r.
            const float cosine = light.directionOuter[3], aperture = light.shapeInner[0], reach = range + aperture;
            const float offset = reach*(cosine*cosine >= 0.5f ? 0.5f/cosine : cosine);
            const float fraction = offset/reach;
            const float radius = max(offset, reach*sqrtf(max(0.0f, 1.0f + fraction*(fraction - 2*cosine)))) + aperture;
            if(radius >= range) return;
            center.add(vec(light.directionOuter[0], light.directionOuter[1], light.directionOuter[2]).mul(offset));
            range = radius + 1e-5f*reach;
        }
    }
}
