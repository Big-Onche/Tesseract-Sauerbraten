#ifndef SAUERRACT_LIGHTTYPES_H
#define SAUERRACT_LIGHTTYPES_H

#include "lights.h"
#include "lighting.h"

// Raster atlas indices and the receiver-query pointer are filled by the existing shadow and occlusion paths.
extern int smminradius;

// Cached for this collected view, shared by tiled, transparent, avatar and volumetric passes.
struct lightshaderparams
{
    // emitterx.w stores planar sidedness: 1 for front only, -1 for both, 0 for no plane.
    vec4 emitter, emitterx, emittery, attenuation, position, color, secondary, spot, shadow;
    vec2 shadowoffset;
    int shadowmap;
    bool ready;

    lightshaderparams() : shadowmap(-1), ready(false) {}
};

struct lightinfo
{
    int ent, shadowmap;
    ushort flags, batched;
    vec o, color, secondarycolor;
    float secondaryradius;
    lightattenuation attenuation;
    float radius, dist;
    bool unbounded;
    vec dir, spotx, spoty;
    int spot;
    float sx1, sy1, sx2, sy2, sz1, sz2;
    occludequery *query;
    mutable lightshaderparams shaderparams;

    lightinfo() {}
    lightinfo(const vec &o, const vec &color, float radius, ushort flags = 0, const vec &dir = vec(0, 0, 0), int spot = 0)
      : ent(-1), shadowmap(-1), flags(flags), batched(~0),
        o(o), color(color), secondarycolor(0, 0, 0), secondaryradius(0), radius(radius), dist(camera1->o.dist(o)), unbounded(false),
        dir(dir), spot(spot), query(NULL)
    {
        if(spot > 0) calcspot();
        calcscissor();
    }
    lightinfo(int i, const extentity &e)
      : ent(i), shadowmap(-1), flags(e.attr5), batched(~0),
        o(e.o), color(0, 0, 0), secondarycolor(0, 0, 0),
        secondaryradius(e.attr1 == 0 ? max(e.secondary.radius, 0.0f) : clamp(e.secondary.radius, 0.0f, float(e.attr1))),
        attenuation(e.attenuation), radius(e.attr1 == 0 ? 2.0f*worldsize : float(e.attr1)), dist(0), unbounded(e.attr1 == 0),
        dir(0, 0, 0), spot(0), query(NULL)
    {
        const animatedlightstate state = evaluatelight(e, lastmillis);
        o = state.o;
        color = state.color;
        secondarycolor = state.secondarycolor;
        dist = camera1->o.dist(o);
        if(e.attached && e.attached->type == ET_SPOTLIGHT)
        {
            dir = vec(e.attached->o).sub(o);
            if(dir.squaredlen() <= 1e-12f) dir = vec(0, 0, 1);
            else dir.normalize();
            spot = clamp(int(e.attached->attr1), 1, 89);
            calcspot();
        }
    }

    void calcspot()
    {
        quat orient(dir, vec(0, 0, dir.z < 0 ? -1 : 1));
        spotx = orient.invertedrotate(vec(1, 0, 0));
        spoty = orient.invertedrotate(vec(0, 1, 0));
    }

    bool noshadow() const
    {
        return flags&L_NOSHADOW || radius <= smminradius;
    }
    bool nospec() const
    {
        return (flags&L_NOSPEC) != 0;
    }
    bool colorshadow() const
    {
        return (flags&L_SMALPHA) != 0;
    }

    void addscissor(float &dx1, float &dy1, float &dx2, float &dy2) const
    {
        dx1 = min(dx1, sx1);
        dy1 = min(dy1, sy1);
        dx2 = max(dx2, sx2);
        dy2 = max(dy2, sy2);
    }

    void addscissor(float &dx1, float &dy1, float &dx2, float &dy2, float &dz1, float &dz2) const
    {
        addscissor(dx1, dy1, dx2, dy2);
        dz1 = min(dz1, sz1);
        dz2 = max(dz2, sz2);
    }

    bool validscissor() const
    {
        return sx1 < sx2 && sy1 < sy2 && sz1 < sz2;
    }

    void calcscissor()
    {
        sx1 = sy1 = sz1 = -1;
        sx2 = sy2 = sz2 = 1;
        const bool aperture = glslversion >= 130 && spot > 0 && ent >= 0 &&
                              renderer::lighting::spotemissionradius(*entities::getents()[ent]) > 0;
        if(spot > 0 && !aperture) calcspotscissor(o, radius, dir, spot, spotx, spoty, sx1, sy1, sx2, sy2, sz1, sz2);
        else calcspherescissor(o, radius, sx1, sy1, sx2, sy2, sz1, sz2);
    }

    bool checkquery() const
    {
        return query && query->owner == this && ::checkquery(query);
    }

    void calcbb(vec &bbmin, vec &bbmax)
    {
        if(spot > 0)
        {
            float spotscale = radius * tan360(spot);
            vec up = vec(spotx).mul(spotscale).abs(), right = vec(spoty).mul(spotscale).abs(), center = vec(dir).mul(radius).add(o);
            bbmin = bbmax = center;
            bbmin.sub(up).sub(right);
            bbmax.add(up).add(right);
            bbmin.min(o);
            bbmax.max(o);
        }
        else
        {
            bbmin = vec(o).sub(radius);
            bbmax = vec(o).add(radius);
        }
    }
};

extern int localshapes, localattenuation, lightparamcalculations, lightparamreuses;
void calclightparams(const lightinfo &l, lightshaderparams &p);

inline const lightshaderparams &getlightparams(const lightinfo &l)
{
    lightshaderparams &p = l.shaderparams;
    // Atlas assignment can happen after collection (including work during occlusion queries).
    if(!p.ready || p.shadowmap != l.shadowmap)
    {
        lightparamcalculations++;
        calclightparams(l, p);
        p.shadowmap = l.shadowmap;
        p.ready = true;
    }
    else lightparamreuses++;
    return p;
}

enum
{
    MAXLIGHTTILEBATCH = 8
};

struct lightrect
{
    uchar x1, y1, x2, y2;

    lightrect() {}
    lightrect(uchar x1, uchar y1, uchar x2, uchar y2) : x1(x1), y1(y1), x2(x2), y2(y2) {}
    lightrect(const lightinfo &l)
    {
        calctilebounds(l.sx1, l.sy1, l.sx2, l.sy2, x1, y1, x2, y2);
    }

    bool outside(const lightrect &o) const
    {
        return x1 >= o.x2 || x2 <= o.x1 || y1 >= o.y2 || y2 <= o.y1;
    }

    bool inside(const lightrect &o) const
    {
        return x1 >= o.x1 && x2 <= o.x2 && y1 >= o.y1 && y2 <= o.y2;
    }

    void intersect(const lightrect &o)
    {
        x1 = max(x1, o.x1);
        y1 = max(y1, o.y1);
        x2 = min(x2, o.x2);
        y2 = min(y2, o.y2);
    }

    bool overlaps(int tx1, int ty1, int tx2, int ty2, const uint *tilemask) const
    {
        if(int(x2) <= tx1 || int(x1) >= tx2 || int(y2) <= ty1 || int(y1) >= ty2) return false;
        if(!tilemask) return true;
        uint xmask = (1<<x2) - (1<<x1);
        for(int y = max(int(y1), ty1), end = min(int(y2), ty2); y < end; y++) if(tilemask[y] & xmask) return true;
        return false;
    }
};

enum
{
    BF_SPOTLIGHT = 1<<0,
    BF_NOSHADOW  = 1<<1,
    BF_SMALPHA   = 1<<2,
    BF_NOSUN     = 1<<3
};

struct lightbatchkey
{
    uchar flags, numlights;
    ushort lights[MAXLIGHTTILEBATCH];
};

struct lightbatch : lightbatchkey
{
    vector<lightrect> rects;

    void reset()
    {
        rects.setsize(0);
    }

    bool overlaps(int tx1, int ty1, int tx2, int ty2, const uint *tilemask) const
    {
        if(!tx1 && !ty1 && tx2 >= lighttilew && ty2 >= lighttileh && !tilemask) return true;
        loopv(rects) if(rects[i].overlaps(tx1, ty1, tx2, ty2, tilemask)) return true;
        return false;
    }
};

extern vector<lightinfo> lights;
extern vector<int> lightorder;
extern vector<lightbatch *> lightbatches;

#endif
