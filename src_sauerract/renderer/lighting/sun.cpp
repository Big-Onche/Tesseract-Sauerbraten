#include "../../engine/engine.h"
#include "lighting.h"

namespace renderer
{
    namespace lighting
    {
        VARFP(lightingsun, 0, 1, 1, invalidatelightinghistory(TEMPORAL_DIRECT));
        FVARFP(lightingsunangularradius, 0, 0.266f, 90, invalidatelightinghistory(TEMPORAL_DIRECT));
        VAR(lightingsundebug, 0, 0, 9);

        bool mapsun(GPULight &sun)
        {
            const bvec &color = getdirectionallightcolor();
            if(color.iszero()) return false;
            const float scale = getdirectionallightscale();
            const vec &direction = getdirectionallightdir();
            const float radius = lightingsunangularradius*RAD;
            const float halfsine = sinf(0.5f*radius);
            const float cap = 2.0f*halfsine*halfsine;
            uint32_t flags = SHADOW | DYNAMIC_SHADOW | SPECULAR | VOLUMETRIC | VISIBLE;
            if(lightingsun && scale > 0) flags |= ENABLED;
            if(cap < 1e-20f) flags |= DELTA;
            sun = makelight(1, SUN, flags, color.tocolor(), scale);
            sun.directionOuter[0] = direction.x;
            sun.directionOuter[1] = direction.y;
            sun.directionOuter[2] = direction.z;
            sun.shapeInner[0] = cap;
            sun.shapeInner[2] = radius;
            return true;
        }
    }
}
