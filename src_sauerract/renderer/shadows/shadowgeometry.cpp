#include "../../engine/engine.h"
#include "../../engine/varender.h"
#include "shadowresources.h"
#include "../hmm.h"
#include "../lighting/lights.h"
#include "../modelbatches.h"

int calcbbsidemask(const ivec &bbmin, const ivec &bbmax, const vec &lightpos, float bias)
{
    const vec lo = vec(bbmin).sub(lightpos), hi = vec(bbmax).sub(lightpos);
    // Test the box against each expanded face pyramid. A rejecting plane
    // must exclude the entire box, including boxes that straddle a face seam.
    int mask = 0;
    loopi(3)
    {
        int j = (i + 1)%3, k = (i + 2)%3;
        float lateral = max(max(lo[j], -hi[j]), max(lo[k], -hi[k]));
        if(hi[i] >= 0 && hi[i]*(1 + bias) >= lateral) mask |= 1<<(2*i);
        if(lo[i] <= 0 && -lo[i]*(1 + bias) >= lateral) mask |= 2<<(2*i);
    }
    return mask;
}

int calcspheresidemask(const vec &p, float radius, float bias)
{
    // p is in the cubemap's local coordinate system
    // bias = border/(size - border)
    float dxyp = p.x + p.y, dxyn = p.x - p.y, axyp = fabs(dxyp), axyn = fabs(dxyn),
          dyzp = p.y + p.z, dyzn = p.y - p.z, ayzp = fabs(dyzp), ayzn = fabs(dyzn),
          dzxp = p.z + p.x, dzxn = p.z - p.x, azxp = fabs(dzxp), azxn = fabs(dzxn);
    int mask = 0x3F;
    radius *= SQRT2;
    if(axyp > bias*axyn + radius) mask &= dxyp < 0 ? ~((1<<0)|(1<<2)) : ~((2<<0)|(2<<2));
    if(axyn > bias*axyp + radius) mask &= dxyn < 0 ? ~((1<<0)|(2<<2)) : ~((2<<0)|(1<<2));
    if(ayzp > bias*ayzn + radius) mask &= dyzp < 0 ? ~((1<<2)|(1<<4)) : ~((2<<2)|(2<<4));
    if(ayzn > bias*ayzp + radius) mask &= dyzn < 0 ? ~((1<<2)|(2<<4)) : ~((2<<2)|(1<<4));
    if(azxp > bias*azxn + radius) mask &= dzxp < 0 ? ~((1<<4)|(1<<0)) : ~((2<<4)|(2<<0));
    if(azxn > bias*azxp + radius) mask &= dzxn < 0 ? ~((1<<4)|(2<<0)) : ~((2<<4)|(1<<0));
    return mask;
}

static int calctrisidemask(const vec &p1, const vec &p2, const vec &p3, float bias)
{
    // p1, p2, p3 are in the cubemap's local coordinate system
    // bias = border/(size - border)
    int mask = 0x3F;
    float dp1 = p1.x + p1.y, dn1 = p1.x - p1.y, ap1 = fabs(dp1), an1 = fabs(dn1),
          dp2 = p2.x + p2.y, dn2 = p2.x - p2.y, ap2 = fabs(dp2), an2 = fabs(dn2),
          dp3 = p3.x + p3.y, dn3 = p3.x - p3.y, ap3 = fabs(dp3), an3 = fabs(dn3);
    if(ap1 > bias*an1 && ap2 > bias*an2 && ap3 > bias*an3)
        mask &= (3<<4)
            | (dp1 >= 0 ? (1<<0)|(1<<2) : (2<<0)|(2<<2))
            | (dp2 >= 0 ? (1<<0)|(1<<2) : (2<<0)|(2<<2))
            | (dp3 >= 0 ? (1<<0)|(1<<2) : (2<<0)|(2<<2));
    if(an1 > bias*ap1 && an2 > bias*ap2 && an3 > bias*ap3)
        mask &= (3<<4)
            | (dn1 >= 0 ? (1<<0)|(2<<2) : (2<<0)|(1<<2))
            | (dn2 >= 0 ? (1<<0)|(2<<2) : (2<<0)|(1<<2))
            | (dn3 >= 0 ? (1<<0)|(2<<2) : (2<<0)|(1<<2));

    dp1 = p1.y + p1.z, dn1 = p1.y - p1.z, ap1 = fabs(dp1), an1 = fabs(dn1),
    dp2 = p2.y + p2.z, dn2 = p2.y - p2.z, ap2 = fabs(dp2), an2 = fabs(dn2),
    dp3 = p3.y + p3.z, dn3 = p3.y - p3.z, ap3 = fabs(dp3), an3 = fabs(dn3);
    if(ap1 > bias*an1 && ap2 > bias*an2 && ap3 > bias*an3)
        mask &= (3<<0)
            | (dp1 >= 0 ? (1<<2)|(1<<4) : (2<<2)|(2<<4))
            | (dp2 >= 0 ? (1<<2)|(1<<4) : (2<<2)|(2<<4))
            | (dp3 >= 0 ? (1<<2)|(1<<4) : (2<<2)|(2<<4));
    if(an1 > bias*ap1 && an2 > bias*ap2 && an3 > bias*ap3)
        mask &= (3<<0)
            | (dn1 >= 0 ? (1<<2)|(2<<4) : (2<<2)|(1<<4))
            | (dn2 >= 0 ? (1<<2)|(2<<4) : (2<<2)|(1<<4))
            | (dn3 >= 0 ? (1<<2)|(2<<4) : (2<<2)|(1<<4));

    dp1 = p1.z + p1.x, dn1 = p1.z - p1.x, ap1 = fabs(dp1), an1 = fabs(dn1),
    dp2 = p2.z + p2.x, dn2 = p2.z - p2.x, ap2 = fabs(dp2), an2 = fabs(dn2),
    dp3 = p3.z + p3.x, dn3 = p3.z - p3.x, ap3 = fabs(dp3), an3 = fabs(dn3);
    if(ap1 > bias*an1 && ap2 > bias*an2 && ap3 > bias*an3)
        mask &= (3<<2)
            | (dp1 >= 0 ? (1<<4)|(1<<0) : (2<<4)|(2<<0))
            | (dp2 >= 0 ? (1<<4)|(1<<0) : (2<<4)|(2<<0))
            | (dp3 >= 0 ? (1<<4)|(1<<0) : (2<<4)|(2<<0));
    if(an1 > bias*ap1 && an2 > bias*ap2 && an3 > bias*ap3)
        mask &= (3<<2)
            | (dn1 >= 0 ? (1<<4)|(2<<0) : (2<<4)|(1<<0))
            | (dn2 >= 0 ? (1<<4)|(2<<0) : (2<<4)|(1<<0))
            | (dn3 >= 0 ? (1<<4)|(2<<0) : (2<<4)|(1<<0));

    return mask;
}


int cullfrustumsides(const vec &lightpos, float lightradius, float size, float border)
{
    int sides = 0x3F, masks[6] = { 3<<4, 3<<4, 3<<0, 3<<0, 3<<2, 3<<2 };
    float scale = (size - 2*border)/size, bias = border / (float)(size - border);
    // check if cone enclosing side would cross frustum plane
    scale = 2 / (scale*scale + 2);
    loopi(5) if(vfcP[i].dist(lightpos) <= -0.03125f)
    {
        vec n = vec(vfcP[i]).div(lightradius);
        float len = scale*n.squaredlen();
        if(n.x*n.x > len) sides &= n.x < 0 ? ~(1<<0) : ~(2 << 0);
        if(n.y*n.y > len) sides &= n.y < 0 ? ~(1<<2) : ~(2 << 2);
        if(n.z*n.z > len) sides &= n.z < 0 ? ~(1<<4) : ~(2 << 4);
    }
    if (vfcP[4].dist(lightpos) >= vfcDfog + 0.03125f)
    {
        vec n = vec(vfcP[4]).div(lightradius);
        float len = scale*n.squaredlen();
        if(n.x*n.x > len) sides &= n.x >= 0 ? ~(1<<0) : ~(2 << 0);
        if(n.y*n.y > len) sides &= n.y >= 0 ? ~(1<<2) : ~(2 << 2);
        if(n.z*n.z > len) sides &= n.z >= 0 ? ~(1<<4) : ~(2 << 4);
    }
    // this next test usually clips off more sides than the former, but occasionally clips fewer/different ones, so do both and combine results
    // check if frustum corners/origin cross plane sides
    // infinite version, assumes frustum corners merely give direction and extend to infinite distance
    vec p = vec(camera1->o).sub(lightpos).div(lightradius);
    float dp = p.x + p.y, dn = p.x - p.y, ap = fabs(dp), an = fabs(dn);
    masks[0] |= ap <= bias*an ? 0x3F : (dp >= 0 ? (1<<0)|(1<<2) : (2<<0)|(2<<2));
    masks[1] |= an <= bias*ap ? 0x3F : (dn >= 0 ? (1<<0)|(2<<2) : (2<<0)|(1<<2));
    dp = p.y + p.z, dn = p.y - p.z, ap = fabs(dp), an = fabs(dn);
    masks[2] |= ap <= bias*an ? 0x3F : (dp >= 0 ? (1<<2)|(1<<4) : (2<<2)|(2<<4));
    masks[3] |= an <= bias*ap ? 0x3F : (dn >= 0 ? (1<<2)|(2<<4) : (2<<2)|(1<<4));
    dp = p.z + p.x, dn = p.z - p.x, ap = fabs(dp), an = fabs(dn);
    masks[4] |= ap <= bias*an ? 0x3F : (dp >= 0 ? (1<<4)|(1<<0) : (2<<4)|(2<<0));
    masks[5] |= an <= bias*ap ? 0x3F : (dn >= 0 ? (1<<4)|(2<<0) : (2<<4)|(1<<0));
    loopi(4)
    {
        vec n;
        switch(i)
        {
            case 0: n.cross(vfcP[0], vfcP[2]); break;
            case 1: n.cross(vfcP[3], vfcP[0]); break;
            case 2: n.cross(vfcP[2], vfcP[1]); break;
            case 3: n.cross(vfcP[1], vfcP[3]); break;
        }
        dp = n.x + n.y, dn = n.x - n.y, ap = fabs(dp), an = fabs(dn);
        if(ap > 0) masks[0] |= dp >= 0 ? (1<<0)|(1<<2) : (2<<0)|(2<<2);
        if(an > 0) masks[1] |= dn >= 0 ? (1<<0)|(2<<2) : (2<<0)|(1<<2);
        dp = n.y + n.z, dn = n.y - n.z, ap = fabs(dp), an = fabs(dn);
        if(ap > 0) masks[2] |= dp >= 0 ? (1<<2)|(1<<4) : (2<<2)|(2<<4);
        if(an > 0) masks[3] |= dn >= 0 ? (1<<2)|(2<<4) : (2<<2)|(1<<4);
        dp = n.z + n.x, dn = n.z - n.x, ap = fabs(dp), an = fabs(dn);
        if(ap > 0) masks[4] |= dp >= 0 ? (1<<4)|(1<<0) : (2<<4)|(2<<0);
        if(an > 0) masks[5] |= dn >= 0 ? (1<<4)|(2<<0) : (2<<4)|(1<<0);
    }
    return sides & masks[0] & masks[1] & masks[2] & masks[3] & masks[4] & masks[5];
}

VAR(smbbcull, 0, 1, 1);
VAR(smdistcull, 0, 1, 1);
VAR(smnodraw, 0, 0, 1);

vec shadoworigin(0, 0, 0), shadowdir(0, 0, 0);
float shadowradius = 0, shadowbias = 0;
int shadowside = 0, shadowspot = 0, shadowtransparent = 0, shadowmaterial = 0;

vtxarray *shadowva = NULL;

static inline void addshadowva(vtxarray *va, float dist)
{
    renderer::hmm::update(va, camera1->o);
    va->rdistance = int(dist);

    int hash = clamp(int(dist*VASORTSIZE/shadowradius), 0, VASORTSIZE-1);
    vtxarray **prev = &vasort[hash], *cur = vasort[hash];

    while(cur && va->rdistance > cur->rdistance)
    {
        prev = &cur->rnext;
        cur = cur->rnext;
    }

    va->rnext = cur;
    *prev = va;
}

void sortshadowvas()
{
    shadowva = NULL;
    vtxarray **last = &shadowva;
    loopi(VASORTSIZE) if(vasort[i])
    {
        vtxarray *va = vasort[i];
        *last = va;
        while(va->rnext) va = va->rnext;
        last = &va->rnext;
    }
}

static inline void getshadowvabb(const vtxarray &v, ivec &bbmin, ivec &bbmax)
{
    if(v.children.length() || v.mapmodels.length()) { bbmin = v.bbmin; bbmax = v.bbmax; }
    else { bbmin = v.geommin; bbmax = v.geommax; }
}

static inline bool getshadowcasterbb(const vtxarray &v, ivec &bbmin, ivec &bbmax, ivec &matmin, ivec &matmax, bool transparent)
{
    getshadowvabb(v, bbmin, bbmax);
    if(!transparent) return false;

    if(v.alphatris)
    {
        bbmin.min(v.alphamin);
        bbmax.max(v.alphamax);
    }
    if(!v.matsurfs) return false;

    bool water = v.watermin.x <= v.watermax.x, glass = v.glassmin.x <= v.glassmax.x;
    if(!water && !glass) return false;
    matmin = water ? v.watermin : v.glassmin;
    matmax = water ? v.watermax : v.glassmax;
    if(water && glass)
    {
        matmin.min(v.glassmin);
        matmax.max(v.glassmax);
    }
    return true;
}

void findshadowvas(vector<vtxarray *> &vas, bool transparent)
{
    loopv(vas)
    {
        vtxarray &v = *vas[i];
        float dist = vadist(&v, shadoworigin);
        if(dist < shadowradius || !smdistcull)
        {
            ivec bbmin, bbmax, matmin, matmax;
            const bool materials = getshadowcasterbb(v, bbmin, bbmax, matmin, matmax, transparent);
            v.shadowmask = smbbcull ? calcbbsidemask(bbmin, bbmax, shadoworigin, shadowbias) : 0x3F;
            v.shadowtransparent = transparent && v.alphatris ? (v.shadowmask & calcbbsidemask(v.alphamin, v.alphamax, shadoworigin, shadowbias)) : 0;
            v.shadowmaterial = materials ? calcbbsidemask(matmin, matmax, shadoworigin, shadowbias) : 0;
            shadowtransparent |= v.shadowtransparent | v.shadowmaterial;
            shadowmaterial |= v.shadowmaterial;
            addshadowva(&v, dist);
            if(v.children.length()) findshadowvas(v.children, transparent);
        }
    }
}

void findcsmshadowvas(vector<vtxarray *> &vas, bool transparent)
{
    loopv(vas)
    {
        vtxarray &v = *vas[i];
        ivec bbmin, bbmax, matmin, matmax;
        const bool materials = getshadowcasterbb(v, bbmin, bbmax, matmin, matmax, transparent);
        v.shadowmask = calcbbcsmsplits(bbmin, bbmax);
        v.shadowmaterial = materials ? calcbbcsmsplits(matmin, matmax) : 0;
        if(v.shadowmask || v.shadowmaterial)
        {
            v.shadowtransparent = transparent && v.alphatris ? (v.shadowmask & calcbbcsmsplits(v.alphamin, v.alphamax)) : 0;
            shadowtransparent |= v.shadowtransparent | v.shadowmaterial;
            shadowmaterial |= v.shadowmaterial;
            float dist = v.shadowmask ? shadowdir.project_bb(bbmin, bbmax) : shadowdir.project_bb(matmin, matmax);
            addshadowva(&v, dist - shadowbias);
            if(v.children.length()) findcsmshadowvas(v.children, transparent);
        }
    }
}

void findrsmshadowvas(vector<vtxarray *> &vas)
{
    loopv(vas)
    {
        vtxarray &v = *vas[i];
        ivec bbmin, bbmax;
        getshadowvabb(v, bbmin, bbmax);
        v.shadowmask = calcbbrsmsplits(bbmin, bbmax);
        if(v.shadowmask)
        {
            float dist = shadowdir.project_bb(bbmin, bbmax) - shadowbias;
            addshadowva(&v, dist);
            if(v.children.length()) findrsmshadowvas(v.children);
        }
    }
}

void findspotshadowvas(vector<vtxarray *> &vas, bool transparent)
{
    loopv(vas)
    {
        vtxarray &v = *vas[i];
        float dist = vadist(&v, shadoworigin);
        if(dist < shadowradius || !smdistcull)
        {
            ivec bbmin, bbmax, matmin, matmax;
            const bool materials = getshadowcasterbb(v, bbmin, bbmax, matmin, matmax, transparent);
            bool insidespot = bbinsidespot(shadoworigin, shadowdir, shadowspot, bbmin, bbmax);
            v.shadowmask = !smbbcull || insidespot ? 1 : 0;
            v.shadowtransparent = transparent && v.alphatris && v.shadowmask &&
                                  bbinsidespot(shadoworigin, shadowdir, shadowspot, v.alphamin, v.alphamax) ? 1 : 0;
            v.shadowmaterial = materials && bbinsidespot(shadoworigin, shadowdir, shadowspot, matmin, matmax) ? 1 : 0;
            shadowtransparent |= v.shadowtransparent | v.shadowmaterial;
            shadowmaterial |= v.shadowmaterial;
            addshadowva(&v, dist);
            if(v.children.length()) findspotshadowvas(v.children, transparent);
        }
    }
}

void findshadowvas(bool transparent)
{
    shadowtransparent = shadowmaterial = 0;
    memclear(vasort);
    switch(shadowmapping)
    {
        case SM_REFLECT: findrsmshadowvas(varoot); break;
        case SM_CUBEMAP: findshadowvas(varoot, transparent); break;
        case SM_CASCADE: findcsmshadowvas(varoot, transparent); break;
        case SM_SPOT: findspotshadowvas(varoot, transparent); break;
    }
    sortshadowvas();
}

void rendershadowmapworld()
{
    gle::enablevertex();
    gle::enabletexcoord1();
    GLuint vbuf = 0, ebuf = 0;
    int previoushmm = -1;
    for(vtxarray *va = shadowva; va; va = va->rnext) if(va->texs && va->shadowmask&(1<<shadowside))
    {
        const renderer::hmm::shadowgeometry geometry = renderer::hmm::getshadowgeometry(*va);
        if(geometry.vbuf != vbuf)
        {
            gle::bindvbo(vbuf = geometry.vbuf);
            const vertex *ptr = 0;
            gle::vertexpointer(sizeof(vertex), ptr->pos.v);
            gle::texcoord1pointer(sizeof(vertex), ptr->basepos.v, GL_FLOAT, 3);
        }
        if(geometry.ebuf != ebuf) gle::bindebo(ebuf = geometry.ebuf);

        if(!smnodraw)
        {
            bool hmmactive = hmmshadowmaps && renderer::hmm::active(va);
            if(hmmactive != previoushmm)
            {
                if(hmmactive) SETSHADER(hmmworldshadow);
                else SETSHADER(smworldrigid);
                previoushmm = hmmactive;
            }
            if(hmmactive)
            {
                renderer::hmm::drawshadowindices(va);
                renderer::hmm::drawinstances(va, 0, va->texs, renderer::hmm::INSTANCE_SHADOW);
            }
            else if(geometry.tris)
            {
                glDrawRangeElements_(GL_TRIANGLES, va->minvert, geometry.maxvert, 3*geometry.tris, GL_UNSIGNED_INT, (uint *)0 + geometry.offset);
                glde++;
                if(renderer::hmm::profile)
                {
                    renderer::hmm::profile->shadowtris += geometry.tris;
                    ++renderer::hmm::profile->shadowdraws;
                }
            }
        }
        xtravertsva += va->verts;
    }
    gle::disablevertex();
    gle::disabletexcoord1();

    // Sky faces are sunlight portals in Sauerbraten. They may close local
    // point-light shadow maps, but must never become CSM sun occluders.
    if(skyshadow && shadowmapping != SM_CASCADE)
    {
        SETSHADER(smworldrigid);
        gle::enablevertex();
        GLuint skybuf = 0;
        for(vtxarray *va = shadowva; va; va = va->rnext) if(va->sky && va->shadowmask&(1<<shadowside))
        {
            const renderer::hmm::shadowgeometry geometry = renderer::hmm::getshadowgeometry(*va);
            if(geometry.vbuf != vbuf)
            {
                gle::bindvbo(vbuf = geometry.vbuf);
                const vertex *ptr = 0;
                gle::vertexpointer(sizeof(vertex), ptr->pos.v);
            }
            if(va->skybuf != skybuf) gle::bindebo(skybuf = va->skybuf);

            if(!smnodraw)
            {
                drawtris(va->sky, (ushort *)0 + va->skyoffset, va->minvert, geometry.maxvert);
                if(renderer::hmm::profile)
                {
                    renderer::hmm::profile->shadowtris += va->sky/3;
                    ++renderer::hmm::profile->shadowdraws;
                }
            }
            xtravertsva += va->sky/3;
        }
    }

    gle::clearvbo();
    gle::clearebo();
    if(skyshadow && shadowmapping != SM_CASCADE)
    {
        gle::disablevertex();
    }
}

static octaentities *shadowmms = NULL;

void findshadowmms()
{
    shadowmms = NULL;
    octaentities **lastmms = &shadowmms;
    for(vtxarray *va = shadowva; va; va = va->rnext) loopvj(va->mapmodels)
    {
        octaentities *oe = va->mapmodels[j];
        switch(shadowmapping)
        {
            case SM_REFLECT:
                break;
            case SM_CASCADE:
                if(!calcbbcsmsplits(oe->bbmin, oe->bbmax))
                    continue;
                break;
            case SM_CUBEMAP:
                if(smdistcull && shadoworigin.dist_to_bb(oe->bbmin, oe->bbmax) >= shadowradius)
                    continue;
                break;
            case SM_SPOT:
                if(smdistcull && shadoworigin.dist_to_bb(oe->bbmin, oe->bbmax) >= shadowradius)
                    continue;
                if(smbbcull && !bbinsidespot(shadoworigin, shadowdir, shadowspot, oe->bbmin, oe->bbmax))
                    continue;
                break;
        }
        oe->rnext = NULL;
        *lastmms = oe;
        lastmms = &oe->rnext;
    }
}

void batchshadowmapmodels(bool skipmesh)
{
    if(!shadowmms) return;
    int nflags = EF_NOVIS|EF_NOSHADOW;
    if(skipmesh) nflags |= EF_SHADOWMESH;
    const vector<extentity *> &ents = entities::getents();
    for(octaentities *oe = shadowmms; oe; oe = oe->rnext) loopvk(oe->mapmodels)
    {
        extentity &e = *ents[oe->mapmodels[k]];
        if(e.flags&nflags) continue;
        e.flags |= EF_RENDER;
    }
    for(octaentities *oe = shadowmms; oe; oe = oe->rnext) loopvj(oe->mapmodels)
    {
        extentity &e = *ents[oe->mapmodels[j]];
        if(!(e.flags&EF_RENDER)) continue;
        rendermapmodel(e);
        e.flags &= ~EF_RENDER;
    }
}

int dynamicshadowvas()
{
    int vis = 0;
    for(vtxarray *va = shadowva; va; va = va->rnext) if(va->dynalphatexs) vis |= va->shadowtransparent;
    return vis;
}

static int hmmshadowvas()
{
    if(!hmmshadowmaps) return 0;
    int vis = 0;
    for(vtxarray *va = shadowva; va; va = va->rnext) if(renderer::hmm::active(va)) vis |= va->shadowmask;
    return vis;
}

int dynamicshadowvabounds(int mask, vec &bbmin, vec &bbmax)
{
    int vis = 0;
    for(vtxarray *va = shadowva; va; va = va->rnext) if(va->shadowmask&mask && (va->dyntexs || renderer::hmm::active(va)))
    {
        bbmin.min(vec(va->geommin));
        bbmax.max(vec(va->geommax));
        vis++;
    }
    return vis;
}

struct shadowmesh
{
    vec origin;
    vec movement;
    float radius;
    vec spotloc;
    int spotangle;
    int type;
    int draws[6];
};

struct shadowdraw
{
    GLuint ebuf, vbuf;
    int offset, tris, next;
    ushort minvert, maxvert;
};

struct shadowverts
{
    static const int SIZE = 1<<13;
    int table[SIZE];
    vector<vec> verts;
    vector<int> chain;

    shadowverts() { clear(); }

    void clear()
    {
        memset(table, -1, sizeof(table));
        chain.setsize(0);
        verts.setsize(0);
    }

    int add(const vec &v)
    {
        uint h = hthash(v)&(SIZE-1);
        for(int i = table[h]; i>=0; i = chain[i]) if(verts[i] == v) return i;
        if(verts.length() >= USHRT_MAX) return -1;
        verts.add(v);
        chain.add(table[h]);
        return table[h] = verts.length()-1;
    }
} shadowverts;
vector<ushort> shadowtris[6];
vector<GLuint> shadowvbos;
hashtable<int, shadowmesh> shadowmeshes;
vector<shadowdraw> shadowdraws;

struct shadowdrawinfo
{
    int last;
    ushort minvert, maxvert;

    shadowdrawinfo() : last(-1) { reset(); }

    void reset() { minvert = USHRT_MAX; maxvert = 0; }
};

static void flushshadowmeshdraws(shadowmesh &m, int sides, shadowdrawinfo draws[6])
{
    int numindexes = 0;
    loopi(sides) numindexes += shadowtris[i].length();
    if(!numindexes) return;

    GLuint ebuf = 0, vbuf = 0;
    glGenBuffers_(1, &ebuf);
    glGenBuffers_(1, &vbuf);
    ushort *indexes = new ushort[numindexes];
    int offset = 0;
    loopi(sides) if(shadowtris[i].length())
    {
        if(draws[i].last < 0) m.draws[i] = shadowdraws.length();
        else shadowdraws[draws[i].last].next = shadowdraws.length();
        draws[i].last = shadowdraws.length();

        shadowdraw &d = shadowdraws.add();
        d.ebuf = ebuf;
        d.vbuf = vbuf;
        d.offset = offset;
        d.tris = shadowtris[i].length()/3;
        d.minvert = draws[i].minvert;
        d.maxvert = draws[i].maxvert;
        d.next = -1;

        memcpy(indexes + offset, shadowtris[i].getbuf(), shadowtris[i].length()*sizeof(ushort));
        offset += shadowtris[i].length();

        shadowtris[i].setsize(0);
        draws[i].reset();
    }

    gle::bindebo(ebuf);
    glBufferData_(GL_ELEMENT_ARRAY_BUFFER, numindexes*sizeof(ushort), indexes, GL_STATIC_DRAW);
    gle::clearebo();
    delete[] indexes;

    gle::bindvbo(vbuf);
    glBufferData_(GL_ARRAY_BUFFER, shadowverts.verts.length()*sizeof(vec), shadowverts.verts.getbuf(), GL_STATIC_DRAW);
    gle::clearvbo();
    shadowverts.clear();

    shadowvbos.add(ebuf);
    shadowvbos.add(vbuf);
}

static inline void addshadowmeshtri(shadowmesh &m, int sides, shadowdrawinfo draws[6], const vec &v0, const vec &v1, const vec &v2)
{
    vec l0 = vec(v0).sub(shadoworigin);
    vec normal = vec().cross(vec(v1).sub(v0), vec(v2).sub(v0));
    float side = l0.dot(normal), margin = vec(normal).abs().dot(m.movement);
    // Reject only faces that stay back-facing throughout the entire source movement box.
    if(smcullside ? side > margin : side < -margin) return;
    vec l1 = vec(v1).sub(shadoworigin), l2 = vec(v2).sub(shadoworigin);
    if(m.movement.iszero())
    {
        if(l0.squaredlen() > shadowradius*shadowradius && l1.squaredlen() > shadowradius*shadowradius &&
           l2.squaredlen() > shadowradius*shadowradius) return;
    }
    else if(shadoworigin.dist_to_bb(vec(v0).min(v1).min(v2), vec(v0).max(v1).max(v2)) > shadowradius) return;
    int sidemask = 0;
    switch(m.type)
    {
        case SM_SPOT:
            sidemask = bbinsidespot(shadoworigin, shadowdir, shadowspot, ivec(vec(v0).min(v1).min(v2)),
                                   ivec(vec(v0).max(v1).max(v2).add(1))) ? 1 : 0;
            break;
        case SM_CUBEMAP:
            if(m.movement.iszero()) sidemask = calctrisidemask(l0.div(shadowradius), l1.div(shadowradius), l2.div(shadowradius), shadowbias);
            else
            {
                // Include any cube face the triangle can enter as the source moves.
                vec bbmin = vec(v0).min(v1).min(v2).sub(m.movement), bbmax = vec(v0).max(v1).max(v2).add(m.movement);
                ivec imin, imax;
                loopi(3) { imin[i] = int(floorf(bbmin[i])); imax[i] = int(ceilf(bbmax[i])); }
                sidemask = calcbbsidemask(imin, imax, shadoworigin, shadowbias);
            }
            break;
    }
    if(!sidemask) return;
    if(shadowverts.verts.length() + 3 >= USHRT_MAX) flushshadowmeshdraws(m, sides, draws);
    int i0 = shadowverts.add(v0), i1 = shadowverts.add(v1), i2 = shadowverts.add(v2);
    ushort minvert = min(i0, min(i1, i2)), maxvert = max(i0, max(i1, i2));
    loopk(sides) if(sidemask&(1<<k))
    {
        shadowdrawinfo &d = draws[k];
        d.minvert = min(d.minvert, minvert);
        d.maxvert = max(d.maxvert, maxvert);
        shadowtris[k].add(i0);
        shadowtris[k].add(i1);
        shadowtris[k].add(i2);
    }
}

template<class T>
static void genshadowmeshtris(shadowmesh &m, int sides, shadowdrawinfo draws[6], const T *edata, int numtris, vertex *vdata)
{
    for(int j = 0; j < 3*numtris; j += 3)
        addshadowmeshtri(m, sides, draws, vdata[edata[j]].pos, vdata[edata[j+1]].pos, vdata[edata[j+2]].pos);
}

static void genshadowmeshmapmodels(shadowmesh &m, int sides, shadowdrawinfo draws[6])
{
    const vector<extentity *> &ents = entities::getents();
    for(octaentities *oe = shadowmms; oe; oe = oe->rnext) loopvk(oe->mapmodels)
    {
        extentity &e = *ents[oe->mapmodels[k]];
        if(e.flags&(EF_NOVIS|EF_NOSHADOW)) continue;
        e.flags |= EF_RENDER;
    }
    vector<triangle> tris;
    for(octaentities *oe = shadowmms; oe; oe = oe->rnext) loopvj(oe->mapmodels)
    {
        extentity &e = *ents[oe->mapmodels[j]];
        if(!(e.flags&EF_RENDER)) continue;
        e.flags &= ~EF_RENDER;


        model *mm = loadmapmodel(e.attr2);
        if(!mm || !mm->shadow || mm->animated() || (mm->alphashadow && mm->alphatested())) continue;

        matrix4x3 orient;
        orient.identity();
        if(e.attr1) orient.rotate_around_z(sincosmod360(e.attr1));
        if(e.attr3) orient.rotate_around_x(sincosmod360(e.attr3));
        if(e.attr4) orient.rotate_around_y(sincosmod360(-e.attr4));
        if(e.attr5 > 0) orient.scale(e.attr5/100.0f);
        orient.settranslation(e.o);
        tris.setsize(0);
        mm->genshadowmesh(tris, orient);

        loopv(tris)
        {
            triangle &t = tris[i];
            addshadowmeshtri(m, sides, draws, t.a, t.b, t.c);
        }

        e.flags |= EF_SHADOWMESH;
    }
}

static void genshadowmesh(int idx, extentity &e)
{
    shadowmesh m;
    m.type = calcshadowinfo(e, m.origin, m.radius, m.spotloc, m.spotangle, shadowbias);
    if(!m.type) return;
    memset(m.draws, -1, sizeof(m.draws));
    m.movement = m.type == SM_CUBEMAP ? lightmovementbounds(e) : vec(0, 0, 0);

    shadowmapping = m.type;
    shadoworigin = m.origin;
    shadowradius = m.radius + m.movement.magnitude();
    shadowdir = m.type == SM_SPOT ? vec(m.spotloc).sub(m.origin).normalize() : vec(0, 0, 0);
    shadowspot = m.spotangle;

    findshadowvas();
    findshadowmms();

    int sides = m.type == SM_SPOT ? 1 : 6;
    shadowdrawinfo draws[6];
    for(vtxarray *va = shadowva; va; va = va->rnext) if(va->shadowmask)
    {
        int offset = 0;
        loopj(va->texs)
        {
            uint length;
            const uint *indices = renderer::hmm::authoredindices(*va, j, offset, length);
            genshadowmeshtris(m, sides, draws, indices, length/3, va->vdata);
            offset += length;
        }
        if(skyshadow && va->sky) genshadowmeshtris(m, sides, draws, va->skydata + va->skyoffset, va->sky/3, va->vdata);
    }
    if(shadowmms) genshadowmeshmapmodels(m, sides, draws);
    flushshadowmeshdraws(m, sides, draws);

    shadowmeshes[idx] = m;

    shadowmapping = 0;
}

void clearshadowmeshes()
{
    if(shadowvbos.length()) { glDeleteBuffers_(shadowvbos.length(), shadowvbos.getbuf()); shadowvbos.setsize(0); }
    if(shadowmeshes.numelems)
    {
        vector<extentity *> &ents = entities::getents();
        loopv(ents)
        {
            extentity &e = *ents[i];
            if(e.flags&EF_SHADOWMESH) e.flags &= ~EF_SHADOWMESH;
        }
    }
    shadowmeshes.clear();
    shadowdraws.setsize(0);
}

VARF(smmesh, 0, 1, 1, { if(!smmesh) clearshadowmeshes(); });

void genshadowmeshes()
{
    clearshadowmeshes();

    if(!smmesh) return;

    renderprogress(0, "generating shadow meshes..");

    vector<extentity *> &ents = entities::getents();
    loopv(ents)
    {
        extentity &e = *ents[i];
        if(e.type != ET_LIGHT) continue;
        genshadowmesh(i, e);
    }
}

shadowmesh *findshadowmesh(int idx, extentity &e)
{
    if(hmmshadowvas()) return NULL;
    shadowmesh *m = shadowmeshes.access(idx);
    if(!m || m->type != shadowmapping || m->radius < shadowradius) return NULL;
    vec offset = vec(shadoworigin).sub(m->origin).abs();
    if(offset.x > m->movement.x || offset.y > m->movement.y || offset.z > m->movement.z) return NULL;
    switch(m->type)
    {
        case SM_SPOT:
            if(!e.attached || e.attached->type != ET_SPOTLIGHT || m->spotloc != e.attached->o || m->spotangle < clamp(int(e.attached->attr1), 1, 89))
                return NULL;
            break;
    }
    return m;
}

void rendershadowmesh(shadowmesh *m)
{
    int draw = m->draws[shadowside];
    if(draw < 0) return;

    SETSHADER(smworldrigid);

    gle::enablevertex();

    GLuint ebuf = 0, vbuf = 0;
    while(draw >= 0)
    {
        shadowdraw &d = shadowdraws[draw];
        if(ebuf != d.ebuf) { gle::bindebo(d.ebuf); ebuf = d.ebuf; }
        if(vbuf != d.vbuf) { gle::bindvbo(d.vbuf); vbuf = d.vbuf; gle::vertexpointer(sizeof(vec), 0); }
        drawtris(3*d.tris, (ushort *)0 + d.offset, d.minvert, d.maxvert);
        if(renderer::hmm::profile)
        {
            renderer::hmm::profile->shadowtris += d.tris;
            ++renderer::hmm::profile->shadowdraws;
        }
        xtravertsva += 3*d.tris;
        draw = d.next;
    }

    gle::disablevertex();
    gle::clearebo();
    gle::clearvbo();
}

void shadowmaskbatchedmodels(bool dynshadow)
{
    using namespace renderer::modelbatches;
    loopv(batchedmodels)
    {
        batchedmodel &b = batchedmodels[i];
        if(b.flags&(MDL_MAPMODEL | MDL_NOSHADOW)) break;
        b.visible = dynshadow && (b.colorscale.a >= 1 || b.flags&(MDL_ONLYSHADOW | MDL_FORCESHADOW)) ? shadowmaskmodel(b.center, b.radius) : 0;
    }
}

int batcheddynamicmodels()
{
    using namespace renderer::modelbatches;
    int visible = 0;
    loopv(batchedmodels)
    {
        batchedmodel &b = batchedmodels[i];
        if(b.flags&MDL_MAPMODEL) break;
        visible |= b.visible;
    }
    loopv(batches)
    {
        modelbatch &b = batches[i];
        if(!(b.flags&MDL_MAPMODEL) || !b.m->animated()) continue;
        for(int j = b.batched; j >= 0;)
        {
            batchedmodel &bm = batchedmodels[j];
            j = bm.next;
            visible |= bm.visible;
        }
    }
    return visible;
}

int batcheddynamicmodelbounds(int mask, vec &bbmin, vec &bbmax)
{
    using namespace renderer::modelbatches;
    int vis = 0;
    loopv(batchedmodels)
    {
        batchedmodel &b = batchedmodels[i];
        if(b.flags&MDL_MAPMODEL) break;
        if(b.visible&mask)
        {
            bbmin.min(vec(b.center).sub(b.radius));
            bbmax.max(vec(b.center).add(b.radius));
            ++vis;
        }
    }
    loopv(batches)
    {
        modelbatch &b = batches[i];
        if(!(b.flags&MDL_MAPMODEL) || !b.m->animated()) continue;
        for(int j = b.batched; j >= 0;)
        {
            batchedmodel &bm = batchedmodels[j];
            j = bm.next;
            if(bm.visible&mask)
            {
                bbmin.min(vec(bm.center).sub(bm.radius));
                bbmax.max(vec(bm.center).add(bm.radius));
                ++vis;
            }
        }
    }
    return vis;
}

void rendershadowmodelbatches(bool dynmodel)
{
    using namespace renderer::modelbatches;
    loopv(batches)
    {
        modelbatch &b = batches[i];
        if(!b.m->shadow || (!dynmodel && (!(b.flags&MDL_MAPMODEL) || b.m->animated()))) continue;
        bool rendered = false;
        for(int j = b.batched; j >= 0;)
        {
            batchedmodel &bm = batchedmodels[j];
            j = bm.next;
            if(!(bm.visible&(1<<shadowside))) continue;
            if(!rendered) { b.m->startrender(); rendered = true; }
            renderbatchedmodel(b.m, bm);
        }
        if(rendered) b.m->endrender();
    }
}

// Keep each model's buffers, textures and shader state bound across its cube faces.
// The caller has already cleared and rendered world geometry for all requested faces.
void rendercubeshadowmodelbatches(int sidemask, const matrix4 *sidematrices, int x, int y, int size, int cullside)
{
    using namespace renderer::modelbatches;
    static vector<int> sidemodels[6];
    loopv(batches)
    {
        modelbatch &b = batches[i];
        if(!b.m->shadow) continue;

        loop(side, 6) sidemodels[side].setsize(0);
        int batchmask = 0;
        for(int j = b.batched; j >= 0; j = batchedmodels[j].next)
        {
            int visible = batchedmodels[j].visible & sidemask;
            batchmask |= visible;
            loop(side, 6) if(visible&(1<<side)) sidemodels[side].add(j);
        }
        if(!batchmask) continue;

        b.m->startrender();
        loop(side, 6) if(batchmask&(1<<side))
        {
            int sidex = x + (side>>1)*size, sidey = y + (side&1)*size;
            glViewport(sidex, sidey, size, size);
            glScissor(sidex, sidey, size, size);
            glCullFace((side & 1) ^ (side >> 2) ^ cullside ? GL_FRONT : GL_BACK);
            shadowside = side;
            shadowmatrix = sidematrices[side];
            GLOBALPARAM(shadowmatrix, shadowmatrix);

            const vector<int> &models = sidemodels[side];
            loopvj(models) renderbatchedmodel(b.m, batchedmodels[models[j]]);
        }
        b.m->endrender();
    }
}
