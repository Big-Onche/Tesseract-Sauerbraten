#include "../../engine/engine.h"
#include "lighting.h"
#include "baking/lightmap.h"
#include "lights.h"
#include "deferred.h"
#include "../shadows/shadows.h"

extern float giscale;

CVAR1R(ambient, 0x191919);
FVARR(ambientscale, 0, 1, 16);

extern void setupsunlight();
CVAR1FR(sunlight, 0,
{
    if(!sunlight.iszero()) setvar("moonlight", 0, true);
    setupsunlight();
    cleardeferredlightshaders();
    clearshadowcache();
});
FVARFR(sunlightscale, 0, 1, 16, setupsunlight());

vec sunlightdir(0, 0, 1);
extern void setsunlightdir();
FVARFR(sunlightyaw, 0, 0, 360, setsunlightdir());
FVARFR(sunlightpitch, -90, 90, 90, setsunlightdir());

CVAR1FR(moonlight, 0,
{
    if(!moonlight.iszero()) setvar("sunlight", 0, true);
    setupsunlight();
    cleardeferredlightshaders();
    clearshadowcache();
});
FVARFR(moonlightscale, 0, 1, 16, setupsunlight());

vec moonlightdir(0, 45*RAD);
extern void setmoonlightdir();
FVARFR(moonlightyaw, 0, 0, 360, setmoonlightdir());
FVARFR(moonlightpitch, -90, 45, 90, setmoonlightdir());

void setmoonlightdir()
{
    moonlightdir = vec(moonlightyaw*RAD, moonlightpitch*RAD);
    loopk(3) if(fabs(moonlightdir[k]) < 1e-5f) moonlightdir[k] = 0;
    moonlightdir.normalize();
    setupsunlight();
}

void setsunlightdir()
{
    sunlightdir = vec(sunlightyaw*RAD, sunlightpitch*RAD);
    loopk(3) if(fabs(sunlightdir[k]) < 1e-5f) sunlightdir[k] = 0;
    sunlightdir.normalize();
    setupsunlight();
}

void setupsunlight()
{
    renderer::lighting::baking::marklightmapsdirty();
    renderer::lighting::invalidatelegacyhistory(renderer::lighting::TEMPORAL_DIRECT);
    clearradiancehintscache();
}

float getdirectionallightvisibility(vec4 *disk)
{
    if(moonlight.iszero()) return getsolareclipsevisibility(disk);
    // The moon cannot eclipse its own light or shadow filter.
    if(disk) *disk = vec4(0, 0, 0, 0);
    return 1.0f;
}

void setambientlightglobals()
{
    float lightscale = 2.0f*ldrscaleb;
    if(!drawtex && editmode && fullbright)
        GLOBALPARAMF(lightscale, fullbrightlevel*lightscale, fullbrightlevel*lightscale, fullbrightlevel*lightscale, 255*lightscale);
    else
        GLOBALPARAMF(lightscale, ambient.x*lightscale*ambientscale, ambient.y*lightscale*ambientscale, ambient.z*lightscale*ambientscale,
                     255*lightscale);
}

void setdirectionallightglobals()
{
    if(!drawtex && editmode && fullbright)
    {
        GLOBALPARAMF(sunlightdir, 0, 0, 0);
        GLOBALPARAMF(sunlightcolor, 0, 0, 0);
        GLOBALPARAMF(giscale, 0);
    }
    else
    {
        GLOBALPARAM(sunlightdir, getdirectionallightdir());
        const bvec &color = getdirectionallightcolor();
        float scale = 2.0f*ldrscaleb*getdirectionallightscale()*getdirectionallightvisibility();
        GLOBALPARAMF(sunlightcolor, color.x*scale, color.y*scale, color.z*scale);
        GLOBALPARAMF(giscale, 2*giscale);
    }
}

namespace renderer
{
    namespace lighting
    {
        VARFP(lightingsun, 0, 1, 1, invalidatelegacyhistory(TEMPORAL_DIRECT));
        FVARFP(lightingsunangularradius, 0, 0.266f, 90, invalidatelegacyhistory(TEMPORAL_DIRECT));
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
