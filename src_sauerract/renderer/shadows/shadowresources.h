#ifndef SAUERRACT_SHADOWRESOURCES_H
#define SAUERRACT_SHADOWRESOURCES_H

#include "../../engine/engine.h"
#include "shadows.h"
#include "../hmm.h"
#include "../lighting/lighting.h"
#include "../lighting/lighttypes.h"

struct shadowcacheval;

struct shadowmapinfo
{
    ushort x, y, size;
    uchar sidemask, transparent, cacheable;
    int light;
    float vsmsigma;
    shadowcacheval *cached;
    renderer::hmm::shadowstate hmmstate;
};

extern vector<shadowmapinfo> shadowmaps;
extern int smfilter, smgather, smalpha, alphashadow, usetexgather;
extern int smviscull, smquery, smnoshadow;
extern int smborder, smborder2, smcullside;
extern float smbias, smbias2;
extern float avatarshadowdist;
extern int csmpcssquality, gi, gidist, rhsplits;
extern float giscale;

extern int lightshadowmeshused, lightshadowfaces;

void rebuildshadowcache();
void resetshadowatlas();
void reservecachedlightshadows(bool deferlocals);
void allocatelightshadow(lightinfo &l, int idx);
// Uses the existing rendered state, including the value for colored directional shadows.
int renderedcsmstate();
bool usecsmpcss();
void binddeferredshadowparams();
void collectparticlesunshadows();
void binddeferredshadowatlas();
void binddeferredshadowauxtextures();
void bindlocalshadowmoments();
vec4 localshadowmomentparams(const shadowmapinfo &sm, bool spot);
void setdeferredshadowglobals();
void bindcsmpcsssampler();

struct shadowmesh;
extern void findshadowvas(bool transparent = false);
extern void findshadowmms();
extern int calcshadowinfo(const extentity &e, vec &origin, float &radius, vec &spotloc, int &spotangle, float &bias);
extern int dynamicshadowvas();
extern int dynamicshadowvabounds(int mask, vec &bbmin, vec &bbmax);
extern void rendershadowmapworld();
extern void batchshadowmapmodels(bool skipmesh = false);
extern int cullfrustumsides(const vec &lightpos, float lightradius, float size, float border);
extern shadowmesh *findshadowmesh(int idx, extentity &e);
extern void rendershadowmesh(shadowmesh *m);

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
