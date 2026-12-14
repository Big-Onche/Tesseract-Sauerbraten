#ifndef SAUERRACT_SHADOWS_H
#define SAUERRACT_SHADOWS_H

#include "../../shared/cube.h"

struct vtxarray;
struct Shader;

enum { SM_NONE = 0, SM_REFLECT, SM_CUBEMAP, SM_CASCADE, SM_SPOT };
extern int shadowmapping;

extern vec shadoworigin, shadowdir;
extern float shadowradius, shadowbias;
extern int shadowside, shadowspot, shadowtransparent, shadowmaterial;
extern matrix4 shadowmatrix;

extern void clearshadowcache();
extern GLenum shadowatlastarget;
extern uint bindreflectioncsm(int shadowunit, int &cascades);
extern int csmshadowmap, csmsplits;
extern void bindvolumetriclighting(int shadowunit, int rhunit, int skyunit, int &csmcount, int &rhcount);

enum class SunShadowDemand { None, Deferred, Required };

extern void rendershadowatlas(SunShadowDemand sunlight = SunShadowDemand::Required, bool deferlocals = false);
extern void setupshadowresources();
extern void cleanupshadowatlas();
extern void cleanupradiancehints();
extern void viewshadowatlas();
extern void viewrsm();
extern void viewrh();
extern int debugshadowatlas, debugrsm, debugrh;

extern void beginshadowqueries();
extern void renderqueryshadows(SunShadowDemand sunlight);
extern void renderrsmgeom(bool dyntex = false);
extern bool useradiancehints();
extern int getradiancehinttextures(unsigned int *textures);
extern void renderradiancehints();
extern void clearradiancehintscache();

extern int calcbbsidemask(const ivec &bbmin, const ivec &bbmax, const vec &lightpos, float bias);
extern int calcspheresidemask(const vec &p, float radius, float bias);
extern int calcbbcsmsplits(const ivec &bbmin, const ivec &bbmax);
extern int calcspherecsmsplits(const vec &center, float radius);
extern int calcbbrsmsplits(const ivec &bbmin, const ivec &bbmax);
extern int calcspherersmsplits(const vec &center, float radius);

static inline bool sphereinsidespot(const vec &dir, int spot, const vec &center, float radius)
{
    const vec2 &sc = sincos360[spot];
    float cdist = dir.dot(center), cradius = radius + sc.y*cdist;
    return sc.x*sc.x*(center.dot(center) - cdist*cdist) <= cradius*cradius;
}

static inline bool bbinsidespot(const vec &origin, const vec &dir, int spot, const ivec &bbmin, const ivec &bbmax)
{
    vec radius = vec(ivec(bbmax).sub(bbmin)).mul(0.5f), center = vec(bbmin).add(radius);
    return sphereinsidespot(dir, spot, center.sub(origin), radius.magnitude());
}

static inline int shadowmaskmodel(const vec &center, float radius)
{
    switch(shadowmapping)
    {
        case SM_REFLECT:
            return calcspherersmsplits(center, radius);
        case SM_CUBEMAP:
        {
            vec scenter = vec(center).sub(shadoworigin);
            float sradius = radius + shadowradius;
            if(scenter.squaredlen() >= sradius*sradius) return 0;
            return calcspheresidemask(scenter, radius, shadowbias);
        }
        case SM_CASCADE:
            return calcspherecsmsplits(center, radius);
        case SM_SPOT:
        {
            vec scenter = vec(center).sub(shadoworigin);
            float sradius = radius + shadowradius;
            return scenter.squaredlen() < sradius*sradius && sphereinsidespot(shadowdir, shadowspot, scenter, radius) ? 1 : 0;
        }
    }
    return 0;
}

extern vtxarray *shadowva;
extern Shader *smalphaworldshader, *rsmworldshader;

extern void renderalphashadow(bool cullside = false);
extern void rendermaterialshadows();
extern void rendershadowmodelbatches(bool dynmodel = true);
extern void rendercubeshadowmodelbatches(int sidemask, const matrix4 *sidematrices, int x, int y, int size, int cullside);
extern void shadowmaskbatchedmodels(bool dynshadow = true);
extern int batcheddynamicmodels();
extern int batcheddynamicmodelbounds(int mask, vec &bbmin, vec &bbmax);

extern void clearshadowmeshes();
extern void genshadowmeshes();

#endif
