// world.cpp: core map management stuff

#include "engine.h"
#include "../renderer/lighting/lighting.h"
#include "../renderer/particles/particles.h"
#include "../renderer/skylight.h"
#include "../renderer/raytracing/raytracing.h"

VARR(mapversion, 1, MAPVERSION, 0);
VARNR(mapscale, worldscale, 1, 0, 0);
VARNR(mapsize, worldsize, 1, 0, 0);
SVARR(maptitle, "Untitled Map by Unknown");
VARNR(emptymap, _emptymap, 1, 0, 0);

VAR(octaentsize, 0, 64, 1024);
VAR(entselradius, 0, 2, 10);

static inline void transformbb(const entity &e, vec &center, vec &radius)
{
    // if(e.attr5 > 0) { float scale = 1; center.mul(scale); radius.mul(scale); }
    rotatebb(center, radius, e.attr1, 0, 0); // rotatebb(center, radius, e.attr1, e.attr3, e.attr4);
}

static inline void mmboundbox(const entity &e, model *m, vec &center, vec &radius)
{
    m->boundbox(center, radius);
    transformbb(e, center, radius);
}

static inline void mmcollisionbox(const entity &e, model *m, vec &center, vec &radius)
{
    m->collisionbox(center, radius);
    transformbb(e, center, radius);
}

static inline void decalboundbox(const entity &e, DecalSlot &s, vec &center, vec &radius)
{
    float size = max(float(e.attr5), 1.0f);
    center = vec(0, s.depth * size/2, 0);
    radius = vec(size/2, s.depth * size/2, size/2);
    rotatebb(center, radius, e.attr2, e.attr3, e.attr4);
}

bool getentboundingbox(const extentity &e, ivec &o, ivec &r)
{
    switch(e.type)
    {
        case ET_EMPTY:
            return false;
        case ET_DECAL:
            {
                DecalSlot &s = lookupdecalslot(e.attr1, false);
                vec center, radius;
                decalboundbox(e, s, center, radius);
                center.add(e.o);
                radius.max(entselradius);
                o = ivec(vec(center).sub(radius));
                r = ivec(vec(center).add(radius).add(1));
                break;
            }
        case ET_MAPMODEL:
            if(model *m = loadmapmodel(e.attr2))
            {
                vec center, radius;
                mmboundbox(e, m, center, radius);
                center.add(e.o);
                radius.max(entselradius);
                o = ivec(vec(center).sub(radius));
                r = ivec(vec(center).add(radius).add(1));
                break;
            }
        // invisible mapmodels use entselradius
        default:
            o = ivec(vec(e.o).sub(entselradius));
            r = ivec(vec(e.o).add(entselradius+1));
            break;
    }
    return true;
}

enum
{
    MODOE_ADD      = 1<<0,
    MODOE_UPDATEBB = 1<<1,
    MODOE_CHANGED  = 1<<2
};

void modifyoctaentity(int flags, int id, extentity &e, cube *c, const ivec &cor, int size, const ivec &bo, const ivec &br, int leafsize, vtxarray *lastva = NULL)
{
    loopoctabox(cor, size, bo, br)
    {
        ivec o(i, cor, size);
        vtxarray *va = c[i].ext && c[i].ext->va ? c[i].ext->va : lastva;
        if(c[i].children != NULL && size > leafsize)
            modifyoctaentity(flags, id, e, c[i].children, o, size>>1, bo, br, leafsize, va);
        else if(flags&MODOE_ADD)
        {
            if(!c[i].ext || !c[i].ext->ents) ext(c[i]).ents = new octaentities(o, size);
            octaentities &oe = *c[i].ext->ents;
            switch(e.type)
            {
                case ET_DECAL:
                    if(va)
                    {
                        va->bbmin.x = -1;
                        if(oe.decals.empty()) va->decals.add(&oe);
                    }
                    oe.decals.add(id);
                    oe.bbmin.min(bo).max(oe.o);
                    oe.bbmax.max(br).min(ivec(oe.o).add(oe.size));
                    break;
                case ET_MAPMODEL:
                    if(loadmapmodel(e.attr2))
                    {
                        if(va)
                        {
                            va->bbmin.x = -1;
                            if(oe.mapmodels.empty()) va->mapmodels.add(&oe);
                        }
                        oe.mapmodels.add(id);
                        oe.bbmin.min(bo).max(oe.o);
                        oe.bbmax.max(br).min(ivec(oe.o).add(oe.size));
                        break;
                    }
                    // invisible mapmodel
                default:
                    oe.other.add(id);
                    break;
            }

        }
        else if(c[i].ext && c[i].ext->ents)
        {
            octaentities &oe = *c[i].ext->ents;
            switch(e.type)
            {
                case ET_DECAL:
                    oe.decals.removeobj(id);
                    if(va)
                    {
                        va->bbmin.x = -1;
                        if(oe.decals.empty()) va->decals.removeobj(&oe);
                    }
                    oe.bbmin = oe.bbmax = oe.o;
                    oe.bbmin.add(oe.size);
                    loopvj(oe.decals)
                    {
                        extentity &e = *entities::getents()[oe.decals[j]];
                        ivec eo, er;
                        if(getentboundingbox(e, eo, er))
                        {
                            oe.bbmin.min(eo);
                            oe.bbmax.max(er);
                        }
                    }
                    oe.bbmin.max(oe.o);
                    oe.bbmax.min(ivec(oe.o).add(oe.size));
                    break;
                case ET_MAPMODEL:
                    if(loadmapmodel(e.attr2))
                    {
                        oe.mapmodels.removeobj(id);
                        if(va)
                        {
                            va->bbmin.x = -1;
                            if(oe.mapmodels.empty()) va->mapmodels.removeobj(&oe);
                        }
                        oe.bbmin = oe.bbmax = oe.o;
                        oe.bbmin.add(oe.size);
                        loopvj(oe.mapmodels)
                        {
                            extentity &e = *entities::getents()[oe.mapmodels[j]];
                            ivec eo, er;
                            if(getentboundingbox(e, eo, er))
                            {
                                oe.bbmin.min(eo);
                                oe.bbmax.max(er);
                            }
                        }
                        oe.bbmin.max(oe.o);
                        oe.bbmax.min(ivec(oe.o).add(oe.size));
                        break;
                    }
                    // invisible mapmodel
                default:
                    oe.other.removeobj(id);
                    break;
            }
            if(oe.mapmodels.empty() && oe.decals.empty() && oe.other.empty())
                freeoctaentities(c[i]);
        }
        if(c[i].ext && c[i].ext->ents) c[i].ext->ents->query = NULL;
        if(va && va!=lastva)
        {
            if(lastva)
            {
                if(va->bbmin.x < 0) lastva->bbmin.x = -1;
            }
            else if(flags&MODOE_UPDATEBB) updatevabb(va);
        }
    }
}

VAR(numoctaents, 1, 0, 0);
vector<int> outsideents;
int spotlights = 0, nospeclights = 0, smalphalights = 0;

static bool modifyoctaent(int flags, int id, extentity &e)
{
    if(e.type == ET_MAPMODEL && (flags&MODOE_CHANGED)) renderer::raytracing::instanceschanged();
    if(flags&MODOE_CHANGED)
    {
        if(e.type == ET_LIGHT) renderer::lighting::maplightchanged(id);
        else if(e.type == ET_SPOTLIGHT) renderer::lighting::mapspotchanged(e.attached);
    }
    if(flags&MODOE_ADD ? e.flags&EF_OCTA : !(e.flags&EF_OCTA)) return false;

    ivec o, r;
    if(!getentboundingbox(e, o, r)) return false;

    if(!insideworld(e.o))
    {
        int idx = outsideents.find(id);
        if(flags&MODOE_ADD)
        {
            if(idx < 0) outsideents.add(id);
        }
        else if(idx >= 0) outsideents.removeunordered(idx);
    }
    else
    {
        int leafsize = octaentsize, limit = max(r.x - o.x, max(r.y - o.y, r.z - o.z));
        while(leafsize < limit) leafsize *= 2;
        int diff = ~(leafsize-1) & ((o.x^r.x)|(o.y^r.y)|(o.z^r.z));
        if(diff && (limit > octaentsize/2 || diff < leafsize*2)) leafsize *= 2;
        modifyoctaentity(flags, id, e, worldroot, ivec(0, 0, 0), worldsize>>1, o, r, leafsize);
    }
    e.flags ^= EF_OCTA;
    if(e.flags&EF_OCTA) ++numoctaents;
    else --numoctaents;
    switch(e.type)
    {
        case ET_LIGHT:
            if(e.attr5&L_NOSPEC) { if(!(flags&MODOE_ADD ? nospeclights++ : --nospeclights)) cleardeferredlightshaders(); }
            if(e.attr5&L_SMALPHA)
            {
                if(!(flags&MODOE_ADD ?  smalphalights++ : --smalphalights)) cleardeferredlightshaders();
            }
            break;
        case ET_SPOTLIGHT: if(!(flags&MODOE_ADD ? spotlights++ : --spotlights)) cleardeferredlightshaders(); break;
        case ET_PARTICLES: clearparticleemitters(); break;
        case ET_MAPMODEL: if(flags&MODOE_CHANGED) renderer::skylight::invalidate(o, r); break;
        case ET_DECAL: if(flags&MODOE_CHANGED) changed(o, r, false); break;
    }
    return true;
}

static inline bool modifyoctaent(int flags, int id)
{
    vector<extentity *> &ents = entities::getents();
    return ents.inrange(id) && modifyoctaent(flags, id, *ents[id]);
}

static inline void addentity(int id)        { modifyoctaent(MODOE_ADD|MODOE_UPDATEBB, id); }
static inline void addentityedit(int id)    { modifyoctaent(MODOE_ADD|MODOE_UPDATEBB|MODOE_CHANGED, id); }
static inline void removeentity(int id)     { modifyoctaent(MODOE_UPDATEBB, id); }
static inline void removeentityedit(int id) { modifyoctaent(MODOE_UPDATEBB|MODOE_CHANGED, id); }

void freeoctaentities(cube &c)
{
    if(!c.ext) return;
    if(entities::getents().length())
    {
        while(c.ext->ents && !c.ext->ents->mapmodels.empty()) removeentity(c.ext->ents->mapmodels.pop());
        while(c.ext->ents && !c.ext->ents->decals.empty())    removeentity(c.ext->ents->decals.pop());
        while(c.ext->ents && !c.ext->ents->other.empty())     removeentity(c.ext->ents->other.pop());
    }
    if(c.ext->ents)
    {
        delete c.ext->ents;
        c.ext->ents = NULL;
    }
}

void entitiesinoctanodes()
{
    vector<extentity *> &ents = entities::getents();
    loopv(ents) modifyoctaent(MODOE_ADD, i, *ents[i]);
}

static inline void findents(octaentities &oe, int low, int high, bool notspawned, const vec &pos, const vec &invradius, vector<int> &found)
{
    vector<extentity *> &ents = entities::getents();
    loopv(oe.other)
    {
        int id = oe.other[i];
        extentity &e = *ents[id];
        if(e.type >= low && e.type <= high && (e.spawned() || notspawned) && vec(e.o).sub(pos).mul(invradius).squaredlen() <= 1) found.add(id);
    }
}

static inline void findents(cube *c, const ivec &o, int size, const ivec &bo, const ivec &br, int low, int high, bool notspawned, const vec &pos, const vec &invradius, vector<int> &found)
{
    loopoctabox(o, size, bo, br)
    {
        if(c[i].ext && c[i].ext->ents) findents(*c[i].ext->ents, low, high, notspawned, pos, invradius, found);
        if(c[i].children && size > octaentsize)
        {
            ivec co(i, o, size);
            findents(c[i].children, co, size>>1, bo, br, low, high, notspawned, pos, invradius, found);
        }
    }
}

void findents(int low, int high, bool notspawned, const vec &pos, const vec &radius, vector<int> &found)
{
    vec invradius(1/radius.x, 1/radius.y, 1/radius.z);
    ivec bo(vec(pos).sub(radius).sub(1)),
         br(vec(pos).add(radius).add(1));
    int diff = (bo.x^br.x) | (bo.y^br.y) | (bo.z^br.z) | octaentsize,
        scale = worldscale-1;
    if(diff&~((1<<scale)-1) || uint(bo.x|bo.y|bo.z|br.x|br.y|br.z) >= uint(worldsize))
    {
        findents(worldroot, ivec(0, 0, 0), 1<<scale, bo, br, low, high, notspawned, pos, invradius, found);
        return;
    }
    cube *c = &worldroot[octastep(bo.x, bo.y, bo.z, scale)];
    if(c->ext && c->ext->ents) findents(*c->ext->ents, low, high, notspawned, pos, invradius, found);
    scale--;
    while(c->children && !(diff&(1<<scale)))
    {
        c = &c->children[octastep(bo.x, bo.y, bo.z, scale)];
        if(c->ext && c->ext->ents) findents(*c->ext->ents, low, high, notspawned, pos, invradius, found);
        scale--;
    }
    if(c->children && 1<<scale >= octaentsize) findents(c->children, ivec(bo).mask(~((2<<scale)-1)), 1<<scale, bo, br, low, high, notspawned, pos, invradius, found);
}

char *entname(entity &e)
{
    static string fullentname;
    copystring(fullentname, entities::entname(e.type));
    const char *einfo = entities::entnameinfo(e);
    if(*einfo)
    {
        concatstring(fullentname, ": ");
        concatstring(fullentname, einfo);
    }
    return fullentname;
}

extern selinfo sel;
extern bool havesel;
int entlooplevel = 0;
int efocus = -1, enthover = -1, entorient = -1, oldhover = -1;
bool undonext = true;

VARF(entediting, 0, 0, 1, { if(!entediting) { entcancel(); efocus = enthover = -1; } });

bool noentedit()
{
    if(!editmode) { conoutf(CON_ERROR, "operation only allowed in edit mode"); return true; }
    return !entediting;
}

bool pointinsel(const selinfo &sel, const vec &o)
{
    return(o.x <= sel.o.x+sel.s.x*sel.grid
        && o.x >= sel.o.x
        && o.y <= sel.o.y+sel.s.y*sel.grid
        && o.y >= sel.o.y
        && o.z <= sel.o.z+sel.s.z*sel.grid
        && o.z >= sel.o.z);
}

vector<int> entgroup;

bool haveselent()
{
    return entgroup.length() > 0;
}

void entcancel()
{
    entgroup.shrink(0);
}

void entadd(int id)
{
    undonext = true;
    entgroup.add(id);
}

undoblock *newundoent()
{
    int numents = entgroup.length();
    if(numents <= 0) return NULL;
    undoblock *u = (undoblock *)new uchar[sizeof(undoblock) + numents*sizeof(undoent)];
    u->numents = numents;
    undoent *e = (undoent *)(u + 1);
    loopv(entgroup)
    {
        e->i = entgroup[i];
        new (&e->e) entitysnapshot(*entities::getents()[entgroup[i]]);
        e++;
    }
    return u;
}

void makeundoent()
{
    if(!undonext) return;
    undonext = false;
    oldhover = enthover;
    undoblock *u = newundoent();
    if(u) addundo(u);
}

void detachentity(extentity &e)
{
    if(!e.attached) return;
    if(e.type == ET_SPOTLIGHT) renderer::lighting::mapspotchanged(e.attached);
    else if(e.type == ET_LIGHT && e.attached->type == ET_SPOTLIGHT) renderer::lighting::mapspotchanged(&e);
    e.attached->attached = NULL;
    e.attached = NULL;
}

VAR(attachradius, 1, 100, 1000);

void attachentity(extentity &e)
{
    switch(e.type)
    {
        case ET_SPOTLIGHT:
            break;

        default:
            if(e.type<ET_GAMESPECIFIC || !entities::mayattach(e)) return;
            break;
    }

    detachentity(e);

    vector<extentity *> &ents = entities::getents();
    int closest = -1;
    float closedist = 1e10f;
    loopv(ents)
    {
        extentity *a = ents[i];
        if(a->attached) continue;
        switch(e.type)
        {
            case ET_SPOTLIGHT:
                if(a->type!=ET_LIGHT) continue;
                break;

            default:
                if(e.type<ET_GAMESPECIFIC || !entities::attachent(e, *a)) continue;
                break;
        }
        float dist = e.o.dist(a->o);
        if(dist < closedist)
        {
            closest = i;
            closedist = dist;
        }
    }
    if(closedist>attachradius) return;
    e.attached = ents[closest];
    ents[closest]->attached = &e;
    if(e.type == ET_SPOTLIGHT) renderer::lighting::mapspotchanged(e.attached);
}

void attachentities()
{
    vector<extentity *> &ents = entities::getents();
    loopv(ents) attachentity(*ents[i]);
}

// convenience macros implicitly define:
// e         entity, currently edited ent
// n         int,    index to currently edited ent
#define addimplicit(f)    { if(entgroup.empty() && enthover>=0) { entadd(enthover); undonext = (enthover != oldhover); f; entgroup.drop(); } else f; }
#define entfocusv(i, f, v){ int n = efocus = (i); if(n>=0) { extentity &e = *v[n]; f; } }
#define entfocus(i, f)    entfocusv(i, f, entities::getents())
#define enteditv(i, f, v) \
{ \
    entfocusv(i, \
    { \
        int oldtype = e.type; \
        removeentityedit(n);  \
        f; \
        if(oldtype!=e.type && (oldtype==ET_LIGHT || e.type==ET_LIGHT)) renderer::lighting::maplightchanged(n, true); \
        if(oldtype!=e.type) detachentity(e); \
        if(e.type!=ET_EMPTY) { addentityedit(n); if(oldtype!=e.type) attachentity(e); } \
        entities::editent(n, true); \
        clearshadowcache(); \
    }, v); \
}
#define entedit(i, f)   enteditv(i, f, entities::getents())
#define addgroup(exp)   { vector<extentity *> &ents = entities::getents(); loopv(ents) entfocusv(i, if(exp) entadd(n), ents); }
#define setgroup(exp)   { entcancel(); addgroup(exp); }
#define groupeditloop(f){ vector<extentity *> &ents = entities::getents(); entlooplevel++; int _ = efocus; loopv(entgroup) enteditv(entgroup[i], f, ents); efocus = _; entlooplevel--; }
#define groupeditpure(f){ if(entlooplevel>0) { entedit(efocus, f); } else { groupeditloop(f); commitchanges(); } }
#define groupeditundo(f){ makeundoent(); groupeditpure(f); }
#define groupedit(f)    { addimplicit(groupeditundo(f)); }

// Selection/hover command; intentionally bypasses persistent entity attributes.
ICOMMAND(lightshape, "iffffff", (int *type, float *radius, float *width, float *height, float *yaw, float *pitch, float *roll),
{
    if(noentedit()) return;
    addimplicit(
    {
        makeundoent();
        loopv(entgroup)
        {
            const int index = entgroup[i];
            extentity &e = *entities::getents()[index];
            if(e.type != ET_LIGHT) continue;
            e.emitter.type = clamp(*type, int(LIGHT_POINT), int(LIGHT_RECTANGLE));
            e.emitter.radius = clamp(*radius, 0.0f, 4096.0f);
            e.emitter.width = clamp(*width, 0.0f, 8192.0f);
            e.emitter.height = clamp(*height, 0.0f, 8192.0f);
            e.emitter.yaw = clamp(*yaw, -360.0f, 360.0f);
            e.emitter.pitch = clamp(*pitch, -360.0f, 360.0f);
            e.emitter.roll = clamp(*roll, -360.0f, 360.0f);
            renderer::lighting::maplightchanged(index);
            entities::editlightemitter(index);
        }
    });
});

ICOMMAND(getlightshape, "", (),
{
    entfocus(efocus, if(e.type == ET_LIGHT)
    {
        const lightshape &s = e.emitter;
        defformatstring(value, "%d %g %g %g %g %g %g", s.type, s.radius, s.width, s.height, s.yaw, s.pitch, s.roll);
        result(value);
    });
});

vec getselpos()
{
    vector<extentity *> &ents = entities::getents();
    if(entgroup.length() && ents.inrange(entgroup[0])) return ents[entgroup[0]]->o;
    if(ents.inrange(enthover)) return ents[enthover]->o;
    return vec(sel.o);
}

undoblock *copyundoents(undoblock *u)
{
    entcancel();
    undoent *e = u->ents();
    loopi(u->numents)
        entadd(e[i].i);
    undoblock *c = newundoent();
    loopi(u->numents) if(e[i].e.type==ET_EMPTY)
        entgroup.removeobj(e[i].i);
    return c;
}

void pasteundoent(int idx, const entity &ue)
{
    if(idx < 0 || idx >= MAXENTS) return;
    vector<extentity *> &ents = entities::getents();
    while(ents.length() < idx) ents.add(entities::newentity())->type = ET_EMPTY;
    int efocus = -1;
    entedit(idx, (entity &)e = ue);
}

static void pasteundoent(int idx, const entitysnapshot &ue)
{
    if(idx < 0 || idx >= MAXENTS) return;
    vector<extentity *> &ents = entities::getents();
    while(ents.length() <= idx) ents.add(entities::newentity())->type = ET_EMPTY;
    int efocus = -1;
    entedit(idx, { (entity &)e = ue; ue.applylight(e); });
}

void pasteundoents(undoblock *u)
{
    undoent *ue = u->ents();
    loopi(u->numents) pasteundoent(ue[i].i, ue[i].e);
}

void entflip()
{
    if(noentedit()) return;
    int d = dimension(sel.orient);
    float mid = sel.s[d]*sel.grid/2+sel.o[d];
    groupeditundo(e.o[d] -= (e.o[d]-mid)*2);
}

void entrotate(int *cw)
{
    if(noentedit()) return;
    int d = dimension(sel.orient);
    int dd = (*cw<0) == dimcoord(sel.orient) ? R[d] : C[d];
    float mid = sel.s[dd]*sel.grid/2+sel.o[dd];
    vec s(sel.o.v);
    groupeditundo(
        e.o[dd] -= (e.o[dd]-mid)*2;
        e.o.sub(s);
        swap(e.o[R[d]], e.o[C[d]]);
        e.o.add(s);
    );
}

void entselectionbox(const entity &e, vec &eo, vec &es)
{
    model *m = NULL;
    const char *mname = entities::entmodel(e);
    if(mname && (m = loadmodel(mname)))
    {
        m->collisionbox(eo, es);
        if(es.x > es.y) es.y = es.x; else es.x = es.y; // square
        es.z = (es.z + eo.z + 1 + entselradius)/2; // enclose ent radius box and model box
        eo.x += e.o.x;
        eo.y += e.o.y;
        eo.z = e.o.z - entselradius + es.z;
    }
    else if(e.type == ET_MAPMODEL && (m = loadmapmodel(e.attr2)))
    {
        mmcollisionbox(e, m, eo, es);
        es.max(entselradius);
        eo.add(e.o);
    }
    else if(e.type == ET_DECAL)
    {
        DecalSlot &s = lookupdecalslot(e.attr1, false);
        decalboundbox(e, s, eo, es);
        es.max(entselradius);
        eo.add(e.o);
    }
    else
    {
        es = vec(entselradius);
        eo = e.o;
    }
    eo.sub(es);
    es.mul(2);
}

VAR(entselsnap, 0, 0, 1);
VAR(entmovingshadow, 0, 1, 1);

extern void boxs(int orient, vec o, const vec &s, float size);
extern void boxs(int orient, vec o, const vec &s);
extern void boxs3D(const vec &o, vec s, int g);
extern bool editmoveplane(const vec &o, const vec &ray, int d, float off, vec &handle, vec &dest, bool first);

int entmoving = 0;

void entdrag(const vec &ray)
{
    if(noentedit() || !haveselent()) return;

    float r = 0, c = 0;
    static vec dest, handle;
    vec eo, es;
    int d = dimension(entorient),
        dc= dimcoord(entorient);

    entfocus(entgroup.last(),
        entselectionbox(e, eo, es);

        if(!editmoveplane(e.o, ray, d, eo[d] + (dc ? es[d] : 0), handle, dest, entmoving==1))
            return;

        ivec g(dest);
        int z = g[d]&(~(sel.grid-1));
        g.add(sel.grid/2).mask(~(sel.grid-1));
        g[d] = z;

        r = (entselsnap ? g[R[d]] : dest[R[d]]) - e.o[R[d]];
        c = (entselsnap ? g[C[d]] : dest[C[d]]) - e.o[C[d]];
    );

    if(entmoving==1) makeundoent();
    groupeditpure(e.o[R[d]] += r; e.o[C[d]] += c);
    entmoving = 2;
}

VAR(showentradius, 0, 1, 1);

void renderentring(const extentity &e, float radius, int axis)
{
    if(radius <= 0) return;
    gle::defvertex();
    gle::begin(GL_LINE_LOOP);
    loopi(16)
    {
        vec p(e.o);
        const vec2 &sc = sincos360[(i*360+8)/16];
        p[axis>=2 ? 1 : 0] += radius*sc.x;
        p[axis>=1 ? 2 : 1] += radius*sc.y;
        gle::attrib(p);
    }
    xtraverts += gle::end();
}

void renderentsphere(const extentity &e, float radius)
{
    if(radius <= 0) return;
    loopk(3) renderentring(e, radius, k);
}

void renderentattachment(const extentity &e)
{
    if(!e.attached) return;
    gle::defvertex();
    gle::begin(GL_LINES);
    gle::attrib(e.o);
    gle::attrib(e.attached->o);
    xtraverts += gle::end();
}

void renderentarrow(const extentity &e, const vec &dir, float radius)
{
    if(radius <= 0) return;
    float arrowsize = min(radius/8, 0.5f);
    vec target = vec(dir).mul(radius).add(e.o), arrowbase = vec(dir).mul(radius - arrowsize).add(e.o), spoke;
    spoke.orthogonal(dir);
    spoke.normalize();
    spoke.mul(arrowsize);

    gle::defvertex();

    gle::begin(GL_LINES);
    gle::attrib(e.o);
    gle::attrib(target);
    xtraverts += gle::end();

    gle::begin(GL_TRIANGLE_FAN);
    gle::attrib(target);
    loopi(5) gle::attrib(vec(spoke).rotate(2*M_PI*i/4.0f, dir).add(arrowbase));
    xtraverts += gle::end();
}

void renderentcone(const extentity &e, const vec &dir, float radius, float angle)
{
    if(radius <= 0) return;
    vec spot = vec(dir).mul(radius*cosf(angle*RAD)).add(e.o), spoke;
    spoke.orthogonal(dir);
    spoke.normalize();
    spoke.mul(radius*sinf(angle*RAD));

    gle::defvertex();

    gle::begin(GL_LINES);
    loopi(8)
    {
        gle::attrib(e.o);
        gle::attrib(vec(spoke).rotate(2*M_PI*i/8.0f, dir).add(spot));
    }
    xtraverts += gle::end();

    gle::begin(GL_LINE_LOOP);
    loopi(8) gle::attrib(vec(spoke).rotate(2*M_PI*i/8.0f, dir).add(spot));
    xtraverts += gle::end();
}

void renderentbox(const extentity &e, const vec &center, const vec &radius, int yaw, int pitch, int roll)
{
    matrix4x3 orient;
    orient.identity();
    orient.settranslation(e.o);
    if(yaw) orient.rotate_around_z(sincosmod360(yaw));
    if(pitch) orient.rotate_around_x(sincosmod360(pitch));
    if(roll) orient.rotate_around_y(sincosmod360(-roll));
    orient.translate(center);

    gle::defvertex();

    vec front[4] = { vec(-radius.x, -radius.y, -radius.z), vec( radius.x, -radius.y, -radius.z), vec( radius.x, -radius.y,  radius.z), vec(-radius.x, -radius.y,  radius.z) },
        back[4] = { vec(-radius.x, radius.y, -radius.z), vec( radius.x, radius.y, -radius.z), vec( radius.x, radius.y,  radius.z), vec(-radius.x, radius.y,  radius.z) };
    loopi(4)
    {
        front[i] = orient.transform(front[i]);
        back[i] = orient.transform(back[i]);
    }

    gle::begin(GL_LINE_LOOP);
    loopi(4) gle::attrib(front[i]);
    xtraverts += gle::end();

    gle::begin(GL_LINES);
    gle::attrib(front[0]);
        gle::attrib(front[2]);
    gle::attrib(front[1]);
        gle::attrib(front[3]);
    loopi(4)
    {
        gle::attrib(front[i]);
        gle::attrib(back[i]);
    }
    xtraverts += gle::end();

    gle::begin(GL_LINE_LOOP);
    loopi(4) gle::attrib(back[i]);
    xtraverts += gle::end();
}

VAR(showlightshapes, 0, 1, 1);

static void renderlightshape(const extentity &e)
{
    if(!showlightshapes) return;
    using namespace renderer::lighting;
    lightshape s = e.emitter;
    const bool physicalView = physical(), spot = physicalView && mapspot(e);
    vec x, y, z;
    s.axes(x, y);
    z.cross(x, y);
    if(spot)
    {
        s.type = LIGHT_DISK;
        s.radius = spotemissionradius(e);
        z = vec(e.attached->o).sub(e.o);
        if(z.squaredlen() > 1e-12f) z.normalize();
        else z = vec(0, 0, 1);
        x.cross(fabsf(z.z) < 0.999f ? vec(0, 0, 1) : vec(1, 0, 0), z).normalize();
        y.cross(z, x);
    }
    else if(physicalView && mappoint(e))
    {
        s.type = LIGHT_SPHERE;
        s.radius = pointemissionradius(e);
    }
    gle::begin(GL_LINES);
    if(s.type == LIGHT_RECTANGLE)
    {
        loopi(4)
        {
            loopj(2)
            {
                int corner = (i+j)%4;
                float u = corner == 1 || corner == 2 ? 0.5f : -0.5f, v = corner >= 2 ? 0.5f : -0.5f;
                gle::attrib(vec(e.o).add(vec(x).mul(u*s.width)).add(vec(y).mul(v*s.height)));
            }
        }
    }
    else
    {
        int rings = s.type == LIGHT_DISK ? 1 : 3;
        loopk(s.type == LIGHT_CAPSULE ? 2 : 1)
        {
            vec center = vec(e.o).add(vec(x).mul(s.type == LIGHT_CAPSULE ? (k ? 0.5f : -0.5f)*s.width : 0));
            loopj(rings) loopi(32)
            {
                vec u = j == 2 ? y : x, v = j == 0 ? y : z;
                loopl(2)
                {
                    float angle = (i+l)*2*M_PI/32;
                    gle::attrib(vec(center).add(vec(u).mul(s.radius*cosf(angle))).add(vec(v).mul(s.radius*sinf(angle))));
                }
            }
        }
        if(s.type == LIGHT_CAPSULE) loopi(4)
        {
            vec offset = vec(i&1 ? y : z).mul(i&2 ? -s.radius : s.radius);
            gle::attrib(vec(e.o).add(offset).sub(vec(x).mul(s.width*0.5f)));
            gle::attrib(vec(e.o).add(offset).add(vec(x).mul(s.width*0.5f)));
        }
    }
    if(physicalView && !spot && (s.type == LIGHT_DISK || s.type == LIGHT_RECTANGLE))
    {
        const float length = max(1.0f, 0.5f*(s.type == LIGHT_DISK ? s.radius : min(s.width, s.height)));
        gle::attrib(e.o);
        gle::attrib(vec(e.o).madd(z, length));
        if(s.twosided)
        {
            gle::attrib(e.o);
            gle::attrib(vec(e.o).madd(z, -length));
        }
    }
    gle::end();
}

void renderentradius(extentity &e, bool color)
{
    switch(e.type)
    {
        case ET_LIGHT:
            if(e.attr1 <= 0) break;
            if(color) gle::colorf(e.attr2/255.0f, e.attr3/255.0f, e.attr4/255.0f);
            {
                extentity visual = e;
                visual.o = evaluatelight(e, lastmillis).o;
                renderentsphere(visual, e.attr1);
                renderlightshape(visual);
            }
            break;

        case ET_SPOTLIGHT:
            if(e.attached)
            {
                if(color) gle::colorf(0, 1, 1);
                float radius = e.attached->attr1;
                if(radius <= 0) break;
                vec dir = vec(e.o).sub(e.attached->o).normalize();
                float angle = clamp(int(e.attr1), 1, 89);
                renderentattachment(e);
                renderentcone(*e.attached, dir, radius, angle);
            }
            break;

        case ET_SOUND:
            if(color) gle::colorf(0, 1, 1);
            renderentsphere(e, e.attr2);
            break;

        case ET_ENVMAP:
        {
            extern int envmapradius;
            if(color) gle::colorf(0, 1, 1);
            renderentsphere(e, e.attr1 ? max(0, min(10000, int(e.attr1))) : envmapradius);
            break;
        }

        case ET_MAPMODEL:
        {
            if(color) gle::colorf(0, 1, 1);
            entities::entradius(e, color);
            vec dir;
            vecfromyawpitch(e.attr1, e.attr3, 1, 0, dir);
            renderentarrow(e, dir, 4);
            break;
        }

        case ET_PLAYERSTART:
        {
            if(color) gle::colorf(0, 1, 1);
            entities::entradius(e, color);
            vec dir;
            vecfromyawpitch(e.attr1, 0, 1, 0, dir);
            renderentarrow(e, dir, 4);
            break;
        }

        case ET_DECAL:
        {
            if(color) gle::colorf(0, 1, 1);
            DecalSlot &s = lookupdecalslot(e.attr1, false);
            float size = max(float(e.attr5), 1.0f);
            renderentbox(e, vec(0, s.depth * size/2, 0), vec(size/2, s.depth * size/2, size/2), e.attr2, e.attr3, e.attr4);
            break;
        }

        default:
            if(e.type>=ET_GAMESPECIFIC)
            {
                if(color) gle::colorf(0, 1, 1);
                entities::entradius(e, color);
            }
            break;
    }
}

static void renderentbox(const vec &eo, vec es)
{
    es.add(eo);

    // bottom quad
    gle::attrib(eo.x, eo.y, eo.z); gle::attrib(es.x, eo.y, eo.z);
    gle::attrib(es.x, eo.y, eo.z); gle::attrib(es.x, es.y, eo.z);
    gle::attrib(es.x, es.y, eo.z); gle::attrib(eo.x, es.y, eo.z);
    gle::attrib(eo.x, es.y, eo.z); gle::attrib(eo.x, eo.y, eo.z);

    // top quad
    gle::attrib(eo.x, eo.y, es.z); gle::attrib(es.x, eo.y, es.z);
    gle::attrib(es.x, eo.y, es.z); gle::attrib(es.x, es.y, es.z);
    gle::attrib(es.x, es.y, es.z); gle::attrib(eo.x, es.y, es.z);
    gle::attrib(eo.x, es.y, es.z); gle::attrib(eo.x, eo.y, es.z);

    // sides
    gle::attrib(eo.x, eo.y, eo.z); gle::attrib(eo.x, eo.y, es.z);
    gle::attrib(es.x, eo.y, eo.z); gle::attrib(es.x, eo.y, es.z);
    gle::attrib(es.x, es.y, eo.z); gle::attrib(es.x, es.y, es.z);
    gle::attrib(eo.x, es.y, eo.z); gle::attrib(eo.x, es.y, es.z);
}

void renderentselection(const vec &o, const vec &ray, bool entmoving)
{
    if(noentedit() || (entgroup.empty() && enthover < 0)) return;
    vec eo, es;

    if(entgroup.length())
    {
        gle::colorub(0, 40, 0);
        gle::defvertex();
        gle::begin(GL_LINES, entgroup.length()*24);
        loopv(entgroup) entfocus(entgroup[i],
            entselectionbox(e, eo, es);
            renderentbox(eo, es);
        );
        xtraverts += gle::end();
    }

    if(enthover >= 0)
    {
        gle::colorub(0, 40, 0);
        entfocus(enthover, entselectionbox(e, eo, es)); // also ensures enthover is back in focus
        boxs3D(eo, es, 1);
        if(entmoving && entmovingshadow==1)
        {
            vec a, b;
            gle::colorub(20, 20, 20);
            (a = eo).x = eo.x - fmod(eo.x, worldsize); (b = es).x = a.x + worldsize; boxs3D(a, b, 1);
            (a = eo).y = eo.y - fmod(eo.y, worldsize); (b = es).y = a.x + worldsize; boxs3D(a, b, 1);
            (a = eo).z = eo.z - fmod(eo.z, worldsize); (b = es).z = a.x + worldsize; boxs3D(a, b, 1);
        }
        gle::colorub(200,0,0);
        boxs(entorient, eo, es);
        boxs(entorient, eo, es, clamp(0.015f*camera1->o.dist(eo)*tan(fovy*0.5f*RAD), 0.1f, 1.0f));
    }

    if(showentradius)
    {
        glDepthFunc(GL_GREATER);
        gle::colorf(0.25f, 0.25f, 0.25f);
        loopv(entgroup) entfocus(entgroup[i], renderentradius(e, false));
        if(enthover>=0) entfocus(enthover, renderentradius(e, false));
        glDepthFunc(GL_LESS);
        loopv(entgroup) entfocus(entgroup[i], renderentradius(e, true));
        if(enthover>=0) entfocus(enthover, renderentradius(e, true));
    }
}

bool enttoggle(int id)
{
    undonext = true;
    int i = entgroup.find(id);
    if(i < 0)
        entadd(id);
    else
        entgroup.remove(i);
    return i < 0;
}

bool hoveringonent(int ent, int orient)
{
    if(noentedit()) return false;
    entorient = orient;
    if((efocus = enthover = ent) >= 0)
        return true;
    efocus   = entgroup.empty() ? -1 : entgroup.last();
    enthover = -1;
    return false;
}

VAR(entitysurf, 0, 0, 1);

ICOMMAND(entadd, "", (),
{
    if(enthover >= 0 && !noentedit())
    {
        if(entgroup.find(enthover) < 0) entadd(enthover);
        if(entmoving > 1) entmoving = 1;
    }
});

ICOMMAND(enttoggle, "", (),
{
    if(enthover < 0 || noentedit() || !enttoggle(enthover)) { entmoving = 0; intret(0); }
    else { if(entmoving > 1) entmoving = 1; intret(1); }
});

ICOMMAND(entmoving, "b", (int *n),
{
    if(*n >= 0)
    {
        if(!*n || enthover < 0 || noentedit()) entmoving = 0;
        else
        {
            if(entgroup.find(enthover) < 0) { entadd(enthover); entmoving = 1; }
            else if(!entmoving) entmoving = 1;
        }
    }
    intret(entmoving);
});

void entpush(int *dir)
{
    if(noentedit()) return;
    int d = dimension(entorient);
    int s = dimcoord(entorient) ? -*dir : *dir;
    if(entmoving)
    {
        groupeditpure(e.o[d] += float(s*sel.grid)); // editdrag supplies the undo
    }
    else
        groupedit(e.o[d] += float(s*sel.grid));
    if(entitysurf==1)
    {
        player->o[d] += float(s*sel.grid);
        player->resetinterp();
    }
}

VAR(entautoviewdist, 0, 25, 100);
void entautoview(int *dir)
{
    if(!haveselent()) return;
    static int s = 0;
    vec v(player->o);
    v.sub(worldpos);
    v.normalize();
    v.mul(entautoviewdist);
    int t = s + *dir;
    s = abs(t) % entgroup.length();
    if(t<0 && s>0) s = entgroup.length() - s;
    entfocus(entgroup[s],
        v.add(e.o);
        renderer::raytracing::invalidatereflectionhistory();
        renderer::lighting::invalidatelightinghistory();
        player->o = v;
        player->resetinterp();
    );
}

COMMAND(entautoview, "i");
COMMAND(entflip, "");
COMMAND(entrotate, "i");
COMMAND(entpush, "i");

void delent()
{
    if(noentedit()) return;
    groupedit(e.type = ET_EMPTY;);
    entcancel();
}

int findtype(char *what)
{
    for(int i = 0; *entities::entname(i); i++) if(strcmp(what, entities::entname(i))==0) return i;
    conoutf(CON_ERROR, "unknown entity type \"%s\"", what);
    return ET_EMPTY;
}

VAR(entdrop, 0, 2, 3);

bool dropentity(entity &e, int drop = -1)
{
    vec radius(4.0f, 4.0f, 4.0f);
    if(drop<0) drop = entdrop;
    if(e.type == ET_MAPMODEL)
    {
        model *m = loadmapmodel(e.attr2);
        if(m)
        {
            vec center;
            mmboundbox(e, m, center, radius);
            radius.x += fabs(center.x);
            radius.y += fabs(center.y);
        }
        radius.z = 0.0f;
    }
    switch(drop)
    {
    case 1:
        if(e.type != ET_LIGHT && e.type != ET_SPOTLIGHT)
            dropenttofloor(&e);
        break;
    case 2:
    case 3:
        int cx = 0, cy = 0;
        if(sel.cxs == 1 && sel.cys == 1)
        {
            cx = (sel.cx ? 1 : -1) * sel.grid / 2;
            cy = (sel.cy ? 1 : -1) * sel.grid / 2;
        }
        e.o = vec(sel.o);
        int d = dimension(sel.orient), dc = dimcoord(sel.orient);
        e.o[R[d]] += sel.grid / 2 + cx;
        e.o[C[d]] += sel.grid / 2 + cy;
        if(!dc)
            e.o[D[d]] -= radius[D[d]];
        else
            e.o[D[d]] += sel.grid + radius[D[d]];

        if(drop == 3)
            dropenttofloor(&e);
        break;
    }
    return true;
}

void dropent()
{
    if(noentedit()) return;
    groupedit(dropentity(e));
}

void attachent()
{
    if(noentedit()) return;
    groupedit(attachentity(e));
}

COMMAND(attachent, "");

VARP(entcamdir, 0, 1, 1);

static int keepents = 0;

extentity *newentity(bool local, const vec &o, int type, int v1, int v2, int v3, int v4, int v5, int &idx, bool fix = true)
{
    vector<extentity *> &ents = entities::getents();
    if(local)
    {
        idx = -1;
        for(int i = keepents; i < ents.length(); i++) if(ents[i]->type == ET_EMPTY) { idx = i; break; }
        if(idx < 0 && ents.length() >= MAXENTS) { conoutf(CON_ERROR, "too many entities"); return NULL; }
    }
    else while(ents.length() < idx) ents.add(entities::newentity())->type = ET_EMPTY;
    extentity &e = *entities::newentity();
    e.o = o;
    e.attr1 = v1;
    e.attr2 = v2;
    e.attr3 = v3;
    e.attr4 = v4;
    e.attr5 = v5;
    e.type = type;
    e.reserved = 0;
    if(local && fix)
    {
        if(entcamdir) switch(type)
        {
            case ET_DECAL:
                if(!e.attr2 && !e.attr3 && !e.attr4)
                {
                    e.attr2 = (int)camera1->yaw;
                    e.attr3 = (int)camera1->pitch;
                    e.attr4 = (int)camera1->roll;
                }
                break;
            case ET_MAPMODEL:
                if(!e.attr1) e.attr1 = (int)camera1->yaw;
                break;
            case ET_PLAYERSTART:
                e.attr5 = e.attr4;
                e.attr4 = e.attr3;
                e.attr3 = e.attr2;
                e.attr2 = e.attr1;
                e.attr1 = (int)camera1->yaw;
                break;
        }
        entities::fixentity(e);
    }
    if(ents.inrange(idx)) { entities::deleteentity(ents[idx]); ents[idx] = &e; }
    else { idx = ents.length(); ents.add(&e); }
    return &e;
}

void newentity(int type, int a1, int a2, int a3, int a4, int a5, bool fix = true)
{
    int idx;
    extentity *t = newentity(true, player->o, type, a1, a2, a3, a4, a5, idx, fix);
    if(!t) return;
    dropentity(*t);
    t->type = ET_EMPTY;
    enttoggle(idx);
    makeundoent();
    entedit(idx, e.type = type);
    commitchanges();
}

void newent(char *what, int *a1, int *a2, int *a3, int *a4, int *a5)
{
    if(noentedit()) return;
    int type = findtype(what);
    if(type != ET_EMPTY)
        newentity(type, *a1, *a2, *a3, *a4, *a5);
}

int entcopygrid;
vector<entitysnapshot> entcopybuf;

void entcopy()
{
    if(noentedit()) return;
    entcopygrid = sel.grid;
    entcopybuf.shrink(0);
    addimplicit({
        loopv(entgroup) entfocus(entgroup[i], entcopybuf.add(e).o.sub(vec(sel.o)));
    });
}

void entpaste()
{
    if(noentedit() || entcopybuf.empty()) return;
    entcancel();
    float m = float(sel.grid)/float(entcopygrid);
    vector<int> pastedtypes;
    loopv(entcopybuf)
    {
        const entitysnapshot &c = entcopybuf[i];
        vec o = vec(c.o).mul(m).add(vec(sel.o));
        int idx;
        extentity *e = newentity(true, o, ET_EMPTY, c.attr1, c.attr2, c.attr3, c.attr4, c.attr5, idx);
        if(!e) continue;
        c.applylight(*e);
        pastedtypes.add(c.type);
        entadd(idx);
        keepents = max(keepents, idx+1);
    }
    keepents = 0;
    int j = 0;
    groupeditundo(e.type = pastedtypes[j++];);
}

void entreplace()
{
    if(noentedit() || entcopybuf.empty()) return;
    const entitysnapshot &c = entcopybuf[0];
    if(entgroup.length() || enthover >= 0)
    {
        groupedit({
            e.type = c.type;
            e.attr1 = c.attr1;
            e.attr2 = c.attr2;
            e.attr3 = c.attr3;
            e.attr4 = c.attr4;
            e.attr5 = c.attr5;
            c.applylight(e);
        });
    }
    else
    {
        newentity(c.type, c.attr1, c.attr2, c.attr3, c.attr4, c.attr5, false);
        groupeditpure(c.applylight(e));
    }
}

COMMAND(newent, "siiiii");
COMMAND(delent, "");
COMMAND(dropent, "");
COMMAND(entcopy, "");
COMMAND(entpaste, "");
COMMAND(entreplace, "");

void entset(char *what, int *a1, int *a2, int *a3, int *a4, int *a5)
{
    if(noentedit()) return;
    int type = findtype(what);
    if(type != ET_EMPTY)
        groupedit(e.type=type;
                  e.attr1=*a1;
                  e.attr2=*a2;
                  e.attr3=*a3;
                  e.attr4=*a4;
                  e.attr5=*a5);
}

void printent(extentity &e, char *buf, int len)
{
    switch(e.type)
    {
        case ET_PARTICLES:
            if(printparticles(e, buf, len)) return;
            break;

        default:
            if(e.type >= ET_GAMESPECIFIC && entities::printent(e, buf, len)) return;
            break;
    }
    nformatstring(buf, len, "%s %d %d %d %d %d", entities::entname(e.type), e.attr1, e.attr2, e.attr3, e.attr4, e.attr5);
}

void nearestent()
{
    if(noentedit()) return;
    int closest = -1;
    float closedist = 1e16f;
    vector<extentity *> &ents = entities::getents();
    loopv(ents)
    {
        extentity &e = *ents[i];
        if(e.type == ET_EMPTY) continue;
        float dist = e.o.dist(player->o);
        if(dist < closedist)
        {
            closest = i;
            closedist = dist;
        }
    }
    if(closest >= 0 && entgroup.find(closest) < 0) entadd(closest);
}

ICOMMAND(enthavesel,"",  (), addimplicit(intret(entgroup.length())));
ICOMMAND(entselect, "e", (uint *body), if(!noentedit()) addgroup(e.type != ET_EMPTY && entgroup.find(n)<0 && executebool(body)));
ICOMMAND(entloop,   "e", (uint *body), if(!noentedit()) { addimplicit(groupeditloop(((void)e, execute(body)))); commitchanges(); });
ICOMMAND(insel,     "",  (), entfocus(efocus, intret(pointinsel(sel, e.o))));
ICOMMAND(entget,    "",  (), entfocus(efocus, string s; printent(e, s, sizeof(s)); result(s)));
ICOMMAND(entindex,  "",  (), intret(efocus));
COMMAND(entset, "siiiii");
COMMAND(nearestent, "");

void enttype(char *type, int *numargs)
{
    if(*numargs >= 1)
    {
        int typeidx = findtype(type);
        if(typeidx != ET_EMPTY) groupedit(e.type = typeidx);
    }
    else entfocus(efocus,
    {
        result(entities::entname(e.type));
    })
}

void entattr(int *attr, int *val, int *numargs)
{
    if(*numargs >= 2)
    {
        if(*attr >= 0 && *attr <= 4)
            groupedit(
                switch(*attr)
                {
                    case 0: e.attr1 = *val; break;
                    case 1: e.attr2 = *val; break;
                    case 2: e.attr3 = *val; break;
                    case 3: e.attr4 = *val; break;
                    case 4: e.attr5 = *val; break;
                }
            );
    }
    else entfocus(efocus,
    {
        switch(*attr)
        {
            case 0: intret(e.attr1); break;
            case 1: intret(e.attr2); break;
            case 2: intret(e.attr3); break;
            case 3: intret(e.attr4); break;
            case 4: intret(e.attr5); break;
        }
    });
}

COMMAND(enttype, "sN");
COMMAND(entattr, "iiN");

int findentity(int type, int index, int attr1, int attr2)
{
    const vector<extentity *> &ents = entities::getents();
    if(index > ents.length()) index = ents.length();
    else for(int i = index; i<ents.length(); i++)
    {
        extentity &e = *ents[i];
        if(e.type==type && (attr1<0 || e.attr1==attr1) && (attr2<0 || e.attr2==attr2))
            return i;
    }
    loopj(index)
    {
        extentity &e = *ents[j];
        if(e.type==type && (attr1<0 || e.attr1==attr1) && (attr2<0 || e.attr2==attr2))
            return j;
    }
    return -1;
}

int spawncycle = -1;

void findplayerspawn(dynent *d, int forceent, int tag) // place at random spawn
{
    int pick = forceent;
    if(pick<0)
    {
        int r = rnd(10)+1;
        pick = spawncycle;
        loopi(r)
        {
            pick = findentity(ET_PLAYERSTART, pick+1, -1, tag);
            if(pick < 0) break;
        }
        if(pick < 0 && tag)
        {
            pick = spawncycle;
            loopi(r)
            {
                pick = findentity(ET_PLAYERSTART, pick+1, -1, 0);
                if(pick < 0) break;
            }
        }
        if(pick >= 0) spawncycle = pick;
    }
    if(pick>=0)
    {
        const vector<extentity *> &ents = entities::getents();
        d->pitch = 0;
        d->roll = 0;
        for(int attempt = pick;;)
        {
            d->o = ents[attempt]->o;
            d->yaw = ents[attempt]->attr1;
            if(entinmap(d, true)) break;
            attempt = findentity(ET_PLAYERSTART, attempt+1, -1, tag);
            if(attempt<0 || attempt==pick)
            {
                d->o = ents[pick]->o;
                d->yaw = ents[pick]->attr1;
                entinmap(d);
                break;
            }
        }
    }
    else
    {
        d->o.x = d->o.y = d->o.z = 0.5f*worldsize;
        d->o.z += 1;
        entinmap(d);
    }
}

void splitocta(cube *c, int size)
{
    if(size <= 0x1000) return;
    loopi(8)
    {
        if(!c[i].children) c[i].children = newcubes(isempty(c[i]) ? F_EMPTY : F_SOLID);
        splitocta(c[i].children, size>>1);
    }
}

void resetmap()
{
    renderer::lighting::mapunloaded();
    renderer::raytracing::mapchanged();
    clearoverrides();
    clearmapsounds();
    resetblendmap();
    clearlights();
    clearpvs();
    clearslots();
    clearparticles();
    renderer::particles::resetmapdefinitions();
    clearstains();
    grass::clearImpulses();
    grass::clearBurnEvents();
    cleardamagescreen();
    clearsleep();
    cancelsel();
    pruneundos();
    clearmapcrc();

    entities::clearents();
    outsideents.setsize(0);
    numoctaents = 0;
    spotlights = 0;
    nospeclights = 0;
    smalphalights = 0;
}

void startmap(const char *name)
{
    game::startmap(name);
    renderer::lighting::maploaded();
}

bool emptymap(int scale, bool force, const char *mname, bool usecfg)    // main empty world creation routine
{
    if(!force && !editmode)
    {
        conoutf(CON_ERROR, "newmap only allowed in edit mode");
        return false;
    }

    resetmap();

    setvar("mapscale", scale<10 ? 10 : (scale>16 ? 16 : scale), true, false);
    setvar("mapsize", 1<<worldscale, true, false);
    setvar("emptymap", 1, true, false);

    texmru.shrink(0);
    freeocta(worldroot);
    worldroot = newcubes(F_EMPTY);
    loopi(4) solidfaces(worldroot[i]);

    if(worldsize > 0x1000) splitocta(worldroot, worldsize>>1);

    clearmainmenu();

    if(usecfg)
    {
        identflags |= IDF_OVERRIDDEN;
        renderer::particles::beginmapdefinitions();
        execfile("sauerract/config/default_map_settings.cfg", false);
        renderer::particles::endmapdefinitions();
        identflags &= ~IDF_OVERRIDDEN;
    }

    allchanged(true);

    startmap(mname);

    return true;
}

bool enlargemap(bool force)
{
    if(!force && !editmode)
    {
        conoutf(CON_ERROR, "mapenlarge only allowed in edit mode");
        return false;
    }
    if(worldsize >= 1<<16) return false;

    while(outsideents.length()) removeentity(outsideents.pop());

    worldscale++;
    worldsize *= 2;
    cube *c = newcubes(F_EMPTY);
    c[0].children = worldroot;
    loopi(3) solidfaces(c[i+1]);
    worldroot = c;

    if(worldsize > 0x1000) splitocta(worldroot, worldsize>>1);

    enlargeblendmap();

    allchanged();

    return true;
}

static bool isallempty(cube &c)
{
    if(!c.children) return isempty(c);
    loopi(8) if(!isallempty(c.children[i])) return false;
    return true;
}

void shrinkmap()
{
    extern int nompedit;
    if(noedit(true) || (nompedit && multiplayer())) return;
    if(worldsize <= 1<<10) return;

    int octant = -1;
    loopi(8) if(!isallempty(worldroot[i]))
    {
        if(octant >= 0) return;
        octant = i;
    }
    if(octant < 0) return;

    while(outsideents.length()) removeentity(outsideents.pop());

    if(!worldroot[octant].children) subdividecube(worldroot[octant], false, false);
    cube *root = worldroot[octant].children;
    worldroot[octant].children = NULL;
    freeocta(worldroot);
    worldroot = root;
    worldscale--;
    worldsize /= 2;

    ivec offset(octant, ivec(0, 0, 0), worldsize);
    vector<extentity *> &ents = entities::getents();
    loopv(ents) ents[i]->o.sub(vec(offset));
    renderer::lighting::maplightschanged();

    shrinkblendmap(octant);

    allchanged();

    conoutf("shrunk map to size %d", worldscale);
}

void newmap(int *i) { bool force = !isconnected(); if(force) game::forceedit(""); if(emptymap(*i, force, NULL)) game::newmap(max(*i, 0)); }
void mapenlarge() { if(enlargemap(false)) game::newmap(-1); }
COMMAND(newmap, "i");
COMMAND(mapenlarge, "");
COMMAND(shrinkmap, "");

void mapname()
{
    result(game::getclientmap());
}

COMMAND(mapname, "");

void mpeditent(int i, const vec &o, int type, int attr1, int attr2, int attr3, int attr4, int attr5, bool local)
{
    if(i < 0 || i >= MAXENTS) return;
    vector<extentity *> &ents = entities::getents();
    if(ents.length()<=i)
    {
        extentity *e = newentity(local, o, type, attr1, attr2, attr3, attr4, attr5, i);
        if(!e) return;
        addentityedit(i);
        attachentity(*e);
    }
    else
    {
        extentity &e = *ents[i];
        removeentityedit(i);
        int oldtype = e.type;
        if(oldtype!=type && (oldtype==ET_LIGHT || type==ET_LIGHT)) renderer::lighting::maplightchanged(i, true);
        if(oldtype!=type) detachentity(e);
        e.type = type;
        e.o = o;
        e.attr1 = attr1; e.attr2 = attr2; e.attr3 = attr3; e.attr4 = attr4; e.attr5 = attr5;
        addentityedit(i);
        if(oldtype!=type) attachentity(e);
    }
    entities::editent(i, local);
    clearshadowcache();
    commitchanges();
}

int getworldsize() { return worldsize; }
int getmapversion() { return mapversion; }

#include "lightfile.h"

void mpeditlightemitter(const char *data)
{
    float values[10];
    if(!lightfile::numbers(data, values, 10, -360, max(int(MAXENTS), 8192), false)) return;
    const int index = int(values[0]), type = int(values[1]);
    vector<extentity *> &ents = entities::getents();
    if(values[0] != index || !ents.inrange(index) || ents[index]->type != ET_LIGHT ||
       values[1] != type || type < LIGHT_POINT || type > LIGHT_RECTANGLE ||
       values[2] < 0 || values[2] > 4096 || values[3] < 0 || values[3] > 8192 || values[4] < 0 || values[4] > 8192 ||
       values[5] > 360 || values[6] > 360 || values[7] > 360 || (values[8] != 0 && values[8] != 1) ||
       values[9] < 0 || values[9] > 64) return;
    extentity &e = *ents[index];
    e.emitter.type = type;
    e.emitter.radius = values[2];
    e.emitter.width = values[3];
    e.emitter.height = values[4];
    e.emitter.yaw = values[5];
    e.emitter.pitch = values[6];
    e.emitter.roll = values[7];
    e.emitter.twosided = values[8] != 0;
    e.animation.intensity = values[9];
    renderer::lighting::maplightchanged(index);
}

static lightfile::record lightrecord(const extentity &e)
{
    using namespace lightfile;
    record r;
    loopi(3) { r.values[POSITION+i] = e.o[i]; }
    r.positioned = true;
    r.values[COLOR] = e.attr2; r.values[COLOR+1] = e.attr3; r.values[COLOR+2] = e.attr4;
    r.values[RANGE] = e.attr1; r.values[FLAGS] = e.attr5;
    r.values[SHAPE] = e.emitter.type; r.values[SOURCE_RADIUS] = e.emitter.radius;
    r.values[WIDTH] = e.emitter.width; r.values[HEIGHT] = e.emitter.height;
    r.values[ORIENTATION] = e.emitter.yaw; r.values[ORIENTATION+1] = e.emitter.pitch; r.values[ORIENTATION+2] = e.emitter.roll;
    r.values[TWO_SIDED] = e.emitter.twosided;
    r.values[PCSS_ENABLED] = e.shadow.enabled; r.values[PCSS_QUALITY] = e.shadow.quality;
    r.values[PCSS_BLOCKERS] = e.shadow.blockers; r.values[PCSS_SAMPLES] = e.shadow.samples;
    r.values[PCSS_PENUMBRA] = e.shadow.penumbra; r.values[PCSS_DISTANCE] = e.shadow.distance; r.values[PCSS_MINPIXELS] = e.shadow.minpixels;
    r.values[SHADOW_ENABLED] = !(e.attr5&L_NOSHADOW);
    r.values[SHADOW_MODE] = e.shadow.mode; r.values[SOFT_SAMPLES] = e.shadow.softsamples;
    r.values[SOFT_MULTIPLIER] = e.shadow.softness; r.values[SOFT_RADIUS] = e.shadow.softradius;
    r.values[SOFT_DISTANCE] = e.shadow.softdistance; r.values[SOFT_MINPIXELS] = e.shadow.softminpixels;
    const lightanimation &a = e.animation;
    r.values[INTENSITY] = a.intensity;
    r.values[FLICKER_AMPLITUDE] = a.flickeramp; r.values[FLICKER_FREQUENCY] = a.flickerfrequency;
    r.values[FLICKER_NOISE] = a.flickernoise; r.values[FLICKER_SEED] = a.flickerseed;
    r.values[OFFSET_AMPLITUDE] = a.offsetamp; r.values[OFFSET_FREQUENCY] = a.offsetfrequency;
    r.values[OFFSET_NOISE] = a.offsetnoise; r.values[OFFSET_SEED] = a.offsetseed; r.values[OFFSET_QUANTIZE] = a.offsetquantize;
    loopi(3) r.values[OFFSET_AXES+i] = a.offsetaxes[i];
    r.values[BLINK_FREQUENCY] = a.blinkfrequency; r.values[BLINK_DUTY] = a.blinkduty;
    r.values[BLINK_PHASE] = a.blinkphase; r.values[BLINK_FADE] = a.blinkfade;
    r.values[SINE_MINIMUM] = a.sineminimum; r.values[SINE_MAXIMUM] = a.sinemaximum; r.values[SINE_PERIOD] = a.sineperiod;
    r.values[SECONDARY_COLOR] = e.secondary.color;
    r.values[SECONDARY_RADIUS] = clamp(e.secondary.radius, 0.0f, float(max(int(e.attr1), 0)));
    r.values[ATTENUATION_ENABLED] = e.attenuation.enabled;
    r.values[ATTENUATION_EXPONENT] = e.attenuation.exponent;
    r.values[ATTENUATION_MINDISTANCE] = e.attenuation.mindistance; r.values[ATTENUATION_EDGE] = e.attenuation.edge;
    return r;
}

static void applylightrecord(extentity &e, const lightfile::record &r)
{
    using namespace lightfile;
    e.emitter.type = int(r.values[SHAPE]); e.emitter.radius = r.values[SOURCE_RADIUS];
    e.emitter.width = r.values[WIDTH]; e.emitter.height = r.values[HEIGHT];
    e.emitter.yaw = r.values[ORIENTATION]; e.emitter.pitch = r.values[ORIENTATION+1]; e.emitter.roll = r.values[ORIENTATION+2];
    e.emitter.twosided = r.values[TWO_SIDED] != 0;
    e.shadow.enabled = int(r.values[PCSS_ENABLED]); e.shadow.quality = int(r.values[PCSS_QUALITY]);
    e.shadow.blockers = int(r.values[PCSS_BLOCKERS]); e.shadow.samples = int(r.values[PCSS_SAMPLES]);
    e.shadow.penumbra = r.values[PCSS_PENUMBRA]; e.shadow.distance = r.values[PCSS_DISTANCE]; e.shadow.minpixels = r.values[PCSS_MINPIXELS];
    // Resolve old sidecars once; the editor and renderer only see the three explicit modes.
    e.shadow.mode = r.values[SHADOW_MODE] < 0 ? (e.shadow.enabled == 0 ? LIGHT_SHADOW_NORMAL : LIGHT_SHADOW_PCSS) : int(r.values[SHADOW_MODE]);
    e.shadow.softsamples = int(r.values[SOFT_SAMPLES]);
    e.shadow.softness = r.values[SOFT_MULTIPLIER]; e.shadow.softradius = r.values[SOFT_RADIUS];
    e.shadow.softdistance = r.values[SOFT_DISTANCE]; e.shadow.softminpixels = r.values[SOFT_MINPIXELS];
    lightanimation &a = e.animation;
    a.intensity = r.values[INTENSITY];
    a.flickeramp = r.values[FLICKER_AMPLITUDE]; a.flickerfrequency = r.values[FLICKER_FREQUENCY];
    a.flickernoise = r.values[FLICKER_NOISE]; a.flickerseed = int(r.values[FLICKER_SEED]);
    a.offsetamp = r.values[OFFSET_AMPLITUDE]; a.offsetfrequency = r.values[OFFSET_FREQUENCY];
    a.offsetnoise = r.values[OFFSET_NOISE]; a.offsetseed = int(r.values[OFFSET_SEED]); a.offsetquantize = r.values[OFFSET_QUANTIZE];
    loopi(3) a.offsetaxes[i] = r.values[OFFSET_AXES+i];
    a.blinkfrequency = r.values[BLINK_FREQUENCY]; a.blinkduty = r.values[BLINK_DUTY];
    a.blinkphase = r.values[BLINK_PHASE]; a.blinkfade = r.values[BLINK_FADE];
    a.sineminimum = r.values[SINE_MINIMUM]; a.sinemaximum = r.values[SINE_MAXIMUM]; a.sineperiod = r.values[SINE_PERIOD];
    e.secondary.color = int(r.values[SECONDARY_COLOR]);
    e.secondary.radius = clamp(r.values[SECONDARY_RADIUS], 0.0f, float(max(int(e.attr1), 0)));
    e.attenuation.enabled = r.values[ATTENUATION_ENABLED] != 0;
    e.attenuation.exponent = r.values[ATTENUATION_EXPONENT];
    e.attenuation.mindistance = r.values[ATTENUATION_MINDISTANCE]; e.attenuation.edge = r.values[ATTENUATION_EDGE];
    if(r.values[SHADOW_ENABLED] >= 0)
    {
        if(r.values[SHADOW_ENABLED] == 0) e.attr5 |= L_NOSHADOW;
        else e.attr5 &= ~L_NOSHADOW;
    }
}

// UI-only formatting: retain full precision in the light state and sidecar.
ICOMMAND(lightuifloat, "f", (float *value),
{
    defformatstring(text, "%.2f", fabsf(*value) < 0.005f ? 0.0f : *value);
    result(text);
});

// Get/set extended light properties on the selected light(s), using the sidecar's validation.
ICOMMAND(lightproperty, "ssN", (const char *name, const char *value, int *numargs),
{
    const lightfile::property *property = NULL;
    loopi(sizeof(lightfile::properties)/sizeof(lightfile::properties[0]))
        if(!strcmp(name, lightfile::properties[i].name)) { property = &lightfile::properties[i]; break; }
    if(!property || property->index < lightfile::INTENSITY)
    {
        conoutf(CON_ERROR, "unknown extended light property: %s", name);
        return;
    }
    if(*numargs < 2)
    {
        entfocus(efocus, if(e.type == ET_LIGHT)
        {
            const lightfile::record r = lightrecord(e);
            string output = "";
            if(property->index == lightfile::SECONDARY_COLOR) formatstring(output, "0x%06X", unsigned(r.values[property->index]));
            else loopi(property->count) concatstring(output, tempformatstring(i ? " %.9g" : "%.9g", r.values[property->index+i]));
            result(output);
        });
        return;
    }
    if(noentedit()) return;
    lightfile::parser parser;
    defformatstring(line, "%s = %s", name, value);
    if(!parser.line("sauerlights 1") || !parser.line("[light]") || !parser.line("position = 0 0 0") ||
       !parser.line(line) || !parser.finish())
    {
        conoutf(CON_ERROR, "invalid value for %s", name);
        return;
    }
    // These properties never change the base entity or octree bounds. Collection evaluates the new state next frame.
    addimplicit(
    {
        makeundoent();
        loopv(entgroup)
        {
            const int index = entgroup[i];
            extentity &e = *entities::getents()[index];
            if(e.type != ET_LIGHT) continue;
            lightfile::record r = lightrecord(e);
            loopj(property->count) r.values[property->index+j] = parser.records[0].values[property->index+j];
            if(property->index >= lightfile::ATTENUATION_EXPONENT && property->index <= lightfile::ATTENUATION_EDGE)
                r.values[lightfile::ATTENUATION_ENABLED] = 1;
            applylightrecord(e, r);
            renderer::lighting::maplightchanged(index);
            if(property->index == lightfile::INTENSITY || property->index == lightfile::TWO_SIDED) entities::editlightemitter(index);
        }
    });
});

static bool collectLightRecords(vector<lightfile::record> &records)
{
    const vector<extentity *> &ents = entities::getents();
    bool extended = false;
    lightfile::record defaults;
    defaults.values[lightfile::SHADOW_MODE] = LIGHT_SHADOW_NORMAL;
    loopv(ents) if(ents[i]->type == ET_LIGHT)
    {
        const lightfile::record &record = records.add(lightrecord(*ents[i]));
        using namespace lightfile;
        // The base attributes are already in the OGZ. Only create a sidecar when it has extra data.
        defaults.values[SHADOW_ENABLED] = record.values[SHADOW_ENABLED];
        extended = extended || memcmp(record.values + SHAPE, defaults.values + SHAPE, (NUMVALUES - SHAPE)*sizeof(float)) != 0;
    }
    return extended;
}

bool saveLightEntities(const char *mapName, bool optional)
{
    defformatstring(filename, "sauerract/maps/%s.lit", mapName);
    defformatstring(tempname, "%s.tmp", filename);
    path(filename);
    path(tempname);
    vector<lightfile::record> records;
    const bool extended = collectLightRecords(records);
    if(optional && !extended && !fileexists(findfile(filename, "r"), "r")) return true;
    vector<char> data;
    lightfile::serialize(records, data);
    stream *file = openfile(tempname, "wb");
    if(!file) { conoutf(CON_ERROR, "unable to create light file %s", tempname); return false; }
    bool written = file->write(data.getbuf(), data.length()-1) == size_t(data.length()-1) && file->flush();
    delete file;
    string source, destination;
    copystring(source, findfile(tempname, "wb"));
    copystring(destination, findfile(filename, "wb"));
    bool replaced = false;
    if(written)
    {
#ifdef WIN32
        replaced = MoveFileExA(source, destination, MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH) != 0;
#else
        replaced = rename(source, destination) == 0;
#endif
    }
    if(!replaced)
    {
        conoutf(CON_ERROR, "unable to save %s; original retained, temporary file: %s", filename, tempname);
        return false;
    }
    conoutf("saved %d lights in %s (version 1)", int(records.length()), filename);
    return true;
}
ICOMMAND(savelight, "", (), saveLightEntities(game::getclientmap(), false));
ICOMMAND(savelights, "", (), saveLightEntities(game::getclientmap(), false));

static int parseLightRecords(stream &file, lightfile::parser &parser)
{
    char line[4096];
    int linenumber = 0;
    while(file.getline(line, sizeof(line)))
    {
        ++linenumber;
        if(strlen(line) == sizeof(line)-1 || !parser.line(line)) return linenumber;
    }
    return file.end() && parser.finish() ? 0 : linenumber + 1;
}

// Coop map transfers send only the OGZ. Older readers stop before this optional trailer.
static const char lighttransfermagic[] = "SauerLightTransfer\n";

bool writeLightTransfer(stream &file)
{
    vector<lightfile::record> records;
    if(!collectLightRecords(records)) return true;
    vector<char> data;
    lightfile::serialize(records, data);
    return file.write(lighttransfermagic, sizeof(lighttransfermagic)-1) == sizeof(lighttransfermagic)-1 &&
           file.write(data.getbuf(), data.length()-1) == size_t(data.length()-1);
}

bool readLightTransfer(stream &file)
{
    char magic[sizeof(lighttransfermagic)-1];
    if(file.read(magic, sizeof(magic)) != sizeof(magic) || memcmp(magic, lighttransfermagic, sizeof(magic))) return false;
    lightfile::parser parser;
    const vector<extentity *> &ents = entities::getents();
    int count = 0;
    loopv(ents) if(ents[i]->type == ET_LIGHT) ++count;
    if(parseLightRecords(file, parser) || parser.records.length() != count)
    {
        conoutf(CON_WARN, "Invalid extended light data in map transfer.");
        return false;
    }
    // The base entities and the trailer use the same order, including light slots between non-light entities.
    int record = 0;
    loopv(ents) if(ents[i]->type == ET_LIGHT) applylightrecord(*ents[i], parser.records[record++]);
    return true;
}

void loadLightEntities(bool msg = true, const char *mapName = NULL)
{
    defformatstring(filename, "sauerract/maps/%s.lit", mapName ? mapName : game::getclientmap());
    stream *file = openutf8file(path(filename), "r");
    if(!file)
    {
        if(msg) conoutf(CON_ERROR, "unable to read light file %s", filename);
        return;
    }
    lightfile::parser parser;
    const int linenumber = parseLightRecords(*file, parser);
    delete file;
    if(linenumber)
    {
        conoutf(CON_ERROR, "invalid light file %s near line %d; current lights retained", filename, linenumber);
        return;
    }
    const vector<extentity *> &ents = entities::getents();
    int occupied = 0;
    loopv(ents) if(ents[i]->type != ET_EMPTY && ents[i]->type != ET_LIGHT) ++occupied;
    if(parser.records.length() > MAXENTS-occupied)
    {
        conoutf(CON_ERROR, "too many lights in %s; current lights retained", filename);
        return;
    }
    // Only commit after the complete file has passed validation.
    entcancel();
    loopv(ents) if(ents[i]->type == ET_LIGHT)
    {
        removeentityedit(i);
        renderer::lighting::maplightchanged(i, true);
        detachentity(*ents[i]);
        ents[i]->type = ET_EMPTY;
    }
    for(int i = 0; i < parser.records.length(); ++i)
    {
        using namespace lightfile;
        const record &r = parser.records[i];
        int idx;
        extentity *e = newentity(true, vec(r.values[POSITION], r.values[POSITION+1], r.values[POSITION+2]), ET_LIGHT,
                                int(r.values[RANGE]), int(r.values[COLOR]), int(r.values[COLOR+1]), int(r.values[COLOR+2]),
                                int(r.values[FLAGS]), idx, false);
        if(!e) break;
        applylightrecord(*e, r);
        addentityedit(idx);
    }
    attachentities();
    clearshadowcache();
    commitchanges();
    if(msg) conoutf("loaded %d lights from %s", int(parser.records.length()), filename);
}
ICOMMAND(loadlight, "", (), loadLightEntities());
ICOMMAND(loadlights, "", (), loadLightEntities());

VARR(maxspotangle, 0, 90, 90);

void clampSpotAngles()
{
    const vector<extentity *> &ents = entities::getents();

    loopv(ents)
    {
        extentity &e = *ents[i];
        if(e.type==ET_SPOTLIGHT && e.attr1 > maxspotangle)
        {
            e.attr1 = maxspotangle;
            renderer::lighting::mapspotchanged(e.attached);
        }
    }
}


