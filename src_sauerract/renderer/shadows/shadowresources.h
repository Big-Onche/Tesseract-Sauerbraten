#ifndef SAUERRACT_SHADOWRESOURCES_H
#define SAUERRACT_SHADOWRESOURCES_H

#include "../../engine/engine.h"
#include "../hmm.h"
#include "../lighting/lighting.h"
#include "../lighting/lighttypes.h"

struct shadowcacheval;

struct shadowmapinfo
{
    ushort x, y, size;
    uchar sidemask, transparent, cacheable;
    int light;
    shadowcacheval *cached;
    renderer::hmm::shadowstate hmmstate;
};

// Phase D can narrow direct access to atlas dimensions and indexed records.
// Deferred submission and light packing use the existing records in place.
#define SHADOWATLAS_SIZE 4096

struct PackNode
{
    PackNode *child1, *child2;
    ushort x, y, w, h;
    int available;

    PackNode(ushort x, ushort y, ushort w, ushort h) : child1(0), child2(0), x(x), y(y), w(w), h(h), available(min(w, h)) {}

    void discardchildren()
    {
        DELETEP(child1);
        DELETEP(child2);
    }

    void forceempty()
    {
        discardchildren();
        available = 0;
    }

    void reset()
    {
        discardchildren();
        available = min(w, h);
    }

    bool resize(int nw, int nh)
    {
        if(w == nw && h == nw) return false;
        discardchildren();
        w = nw;
        h = nh;
        available = min(w, h);
        return true;
    }

    ~PackNode()
    {
        discardchildren();
    }

    bool insert(ushort &tx, ushort &ty, ushort tw, ushort th);
    void reserve(ushort tx, ushort ty, ushort tw, ushort th);
};

extern PackNode shadowatlaspacker;
extern vector<shadowmapinfo> shadowmaps;
extern GLenum shadowatlastarget;
extern GLuint shadowcolortex, shadowblanktex, shadowfiltertex;
extern int smfilter, smgather, smalpha, alphashadow, usetexgather;
extern int smviscull, smquery, smnoshadow;
extern int smborder, smborder2, smcullside;
extern float smbias, smbias2;
extern float avatarshadowdist;
extern int csmpcssquality, gi, gidist, rhsplits;
extern float giscale;
extern GLuint rhtex[8];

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
void binddeferredpcsssampler();

struct shadowmesh;
extern void findshadowvas(bool transparent = false);
extern void findshadowmms();
extern int calcshadowinfo(const extentity &e, vec &origin, float &radius, vec &spotloc, int &spotangle, float &bias);
extern int dynamicshadowvas();
extern int hmmshadowvas();
extern int dynamicshadowvabounds(int mask, vec &bbmin, vec &bbmax);
extern void rendershadowmapworld();
extern void batchshadowmapmodels(bool skipmesh = false);
extern int calctrisidemask(const vec &p1, const vec &p2, const vec &p3, float bias);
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
