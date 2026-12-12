#ifndef SAUERRACT_LIGHTSHADOWS_H
#define SAUERRACT_LIGHTSHADOWS_H

#include "engine.h"
#include "../renderer/hmm.h"
#include "../renderer/lighting/lighting.h"
#include "../renderer/lighting/lighttypes.h"

struct shadowcacheval;

struct shadowmapinfo
{
    ushort x, y, size;
    uchar sidemask, transparent, cacheable;
    int light;
    shadowcacheval *cached;
    renderer::hmm::shadowstate hmmstate;
};

// The atlas, cache and cascade implementation stay in renderlights.cpp until Phase C.
#define SHADOWATLAS_SIZE 4096

extern PackNode shadowatlaspacker;
extern vector<shadowmapinfo> shadowmaps;
extern GLenum shadowatlastarget;
extern GLuint shadowcolortex, shadowblanktex, shadowfiltertex, csmpcsssampler;
extern int smfilter, smgather, smalpha, alphashadow, usetexgather;
extern int smviscull, smquery, smnoshadow, debugshadowatlas;
extern int smborder, smborder2, smcullside;
extern float smbias, smbias2;
extern int csmpcssquality, gi, gidist, rhsplits;
extern float giscale;
extern GLuint rhtex[8];

void reservecachedlightshadows();
void allocatelightshadow(lightinfo &l, int idx);
// Uses the existing rendered state, including the value for colored directional shadows.
int renderedcsmstate();
bool usecsmpcss();
void binddeferredshadowparams();
void collectparticlesunshadows();

static inline bool usegatherforsm()
{
    return smfilter > 1 && smgather && hasTG && usetexgather;
}
static inline bool usesmcomparemode()
{
    return !usegatherforsm() || (hasTG && hasGPU5 && usetexgather > 1);
}

static inline void setsmnoncomparemode() // use texture gather
{
    glTexParameteri(shadowatlastarget, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
}

static inline void setsmcomparemode() // use embedded shadow cmp
{
    glTexParameteri(shadowatlastarget, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
}

extern int volumetric;

static inline bool deferlocalshadows(const lightinfo &light)
{
    if(light.ent < 0 || (volumetric && (light.flags & L_VOLUMETRIC))) return false;
    using namespace renderer::lighting;
    const extentity &entity = *entities::getents()[light.ent];
    return light.spot ? mapspot(entity) : (lightingpoint && mappoint(entity)) || maparea(entity);
}

#endif
