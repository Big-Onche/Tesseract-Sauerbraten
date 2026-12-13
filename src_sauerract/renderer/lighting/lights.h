#ifndef SAUERRACT_LIGHTS_H
#define SAUERRACT_LIGHTS_H

#include "../../engine/engine.h"

extern bvec ambient, sunlight, moonlight;
extern float ambientscale, sunlightscale, moonlightscale;
extern float locallightscale;
extern float sunlightyaw, sunlightpitch, moonlightyaw, moonlightpitch;
extern vec sunlightdir, moonlightdir;
extern bool getatmospheremoon(vec &direction, float &halfangle);
extern float getsolareclipsevisibility(vec4 *disk = NULL);

// Lighting effects share one directional source; celestial positions remain independent.
inline const bvec &getdirectionallightcolor()
{
    return moonlight.iszero() ? sunlight : moonlight;
}

inline const vec &getdirectionallightdir()
{
    return moonlight.iszero() ? sunlightdir : moonlightdir;
}

inline float getdirectionallightscale()
{
    return moonlight.iszero() ? sunlightscale : moonlightscale;
}

inline float getdirectionallightyaw()
{
    return moonlight.iszero() ? sunlightyaw : moonlightyaw;
}

inline float getdirectionallightpitch()
{
    return moonlight.iszero() ? sunlightpitch : moonlightpitch;
}

extern float getdirectionallightvisibility(vec4 *disk = NULL);

inline int authoredlightflags(const extentity &e)
{
    if(e.shadow.enabled == 0) return e.attr5 | L_NOSHADOW;
    if(e.shadow.enabled > 0) return e.attr5 & ~L_NOSHADOW;
    return e.attr5;
}

// A deterministic snapshot. Render passes consume the collected lightinfo made from this state.
struct animatedlightstate
{
    vec o, color, secondarycolor;
    float intensity;
};
extern animatedlightstate evaluatelight(const extentity &e, int millis);

// Conservative source displacement for visibility culling and prebuilt shadow geometry.
inline vec lightmovementbounds(const extentity &e)
{
    const lightanimation &a = e.animation;
    vec movement(0, 0, 0);
    if(a.offsetamp > 0 && a.offsetfrequency > 0)
    {
        movement = vec(a.offsetaxes).abs().mul(a.offsetamp);
        if(a.offsetquantize > 0) movement.add(0.5f*a.offsetquantize);
        loopi(3) movement[i] += 1e-6f*max(fabsf(e.o[i]), 1.0f);
    }
    return movement;
}

#define LIGHTTILE_MAXW 16
#define LIGHTTILE_MAXH 16

extern int lighttilealignw, lighttilealignh, lighttilevieww, lighttileviewh, lighttilew, lighttileh;

// Receiver tile masks filled by world geometry, materials and models.
extern uint alphatiles[LIGHTTILE_MAXH];
extern uint matliquidtiles[LIGHTTILE_MAXH], matsolidtiles[LIGHTTILE_MAXH];
extern uint transmdltiles[LIGHTTILE_MAXH];

template<class T>
inline void calctilebounds(float sx1, float sy1, float sx2, float sy2, T &bx1, T &by1, T &bx2, T &by2)
{
    int tx1 = max(int(floor(((sx1 + 1)*0.5f*vieww)/lighttilealignw)), 0),
        ty1 = max(int(floor(((sy1 + 1)*0.5f*viewh)/lighttilealignh)), 0),
        tx2 = min(int(ceil(((sx2 + 1)*0.5f*vieww)/lighttilealignw)), lighttilevieww),
        ty2 = min(int(ceil(((sy2 + 1)*0.5f*viewh)/lighttilealignh)), lighttileviewh);
    bx1 = T((tx1 * lighttilew) / lighttilevieww);
    by1 = T((ty1 * lighttileh) / lighttileviewh);
    bx2 = T((tx2 * lighttilew + lighttilevieww - 1) / lighttilevieww);
    by2 = T((ty2 * lighttileh + lighttileviewh - 1) / lighttileviewh);
}

static inline void masktiles(uint *tiles, float sx1, float sy1, float sx2, float sy2)
{
    int tx1, ty1, tx2, ty2;
    calctilebounds(sx1, sy1, sx2, sy2, tx1, ty1, tx2, ty2);
    for(int ty = ty1; ty < ty2; ty++) tiles[ty] |= ((1<<(tx2-tx1))-1)<<tx1;
}

extern void updatedynlights();
extern int finddynlights();
extern bool getdynlight(int n, vec &o, float &radius, vec &color, vec &dir, int &spot, int &flags);

namespace renderer
{
    namespace lighting
    {
        void updatelegacyentitylight(const extentity &e, bool add);
        void resetlegacyentitylights();
    }
}

#endif
