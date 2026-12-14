#include "../../engine/engine.h"
#include "shadowresources.h"
#include "../lighting/deferred.h"
#include "../lighting/baking/lightmap.h"
#include "../lighting/lightprofile.h"
#include "../lighting/probes/probes.h"
#include "../particles/particles.h"
#include "../profiler.h"
#include "../skylight.h"

CVAR1R(shadowmapambient, 0x191919);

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

bool PackNode::insert(ushort &tx, ushort &ty, ushort tw, ushort th)
{
    if((available < tw && available < th) || w < tw || h < th)
        return false;
    if(child1)
    {
        bool inserted = child1->insert(tx, ty, tw, th) ||
                        child2->insert(tx, ty, tw, th);
        available = max(child1->available, child2->available);
        if(!available) discardchildren();
        return inserted;
    }
    if(w == tw && h == th)
    {
        available = 0;
        tx = x;
        ty = y;
        return true;
    }

    if(w - tw > h - th)
    {
        child1 = new PackNode(x, y, tw, h);
        child2 = new PackNode(x + tw, y, w - tw, h);
    }
    else
    {
        child1 = new PackNode(x, y, w, th);
        child2 = new PackNode(x, y + th, w, h - th);
    }

    bool inserted = child1->insert(tx, ty, tw, th);
    available = max(child1->available, child2->available);
    return inserted;
}

void PackNode::reserve(ushort tx, ushort ty, ushort tw, ushort th)
{
    if(tx + tw <= x || tx >= x + w || ty + th <= y || ty >= y + h) return;
    if(child1)
    {
        child1->reserve(tx, ty, tw, th);
        child2->reserve(tx, ty, tw, th);
        available = max(child1->available, child2->available);
        return;
    }
    int dx1 = tx - x, dx2 = x + w - tx - tw, dx = max(dx1, dx2),
        dy1 = ty - y, dy2 = y + h - ty - th, dy = max(dy1, dy2),
        split;
    if(dx > dy)
    {
        if(dx1 > dx2) split = min(dx1, int(w));
        else split = w - max(dx2, 0);
        if(w - split <= 0)
        {
            w = split;
            available = min(w, h);
            if(dy > 0) reserve(tx, ty, tw, th);
            else if(tx <= x && tx + tw >= x + w) available = 0;
            return;
        }
        if(split <= 0)
        {
            x += split;
            w -= split;
            available = min(w, h);
            if(dy > 0) reserve(tx, ty, tw, th);
            else if(tx <= x && tx + tw >= x + w) available = 0;
            return;
        }
        child1 = new PackNode(x, y, split, h);
        child2 = new PackNode(x + split, y, w - split, h);
    }
    else
    {
        if(dy1 > dy2) split = min(dy1, int(h));
        else split = h - max(dy2, 0);
        if(h - split <= 0)
        {
            h = split;
            available = min(w, h);
            if(dx > 0) reserve(tx, ty, tw, th);
            else if(ty <= y && ty + th >= y + h) available = 0;
            return;
        }
        if(split <= 0)
        {
            y += split;
            h -= split;
            available = min(w, h);
            if(dx > 0) reserve(tx, ty, tw, th);
            else if(ty <= y && ty + th >= y + h) available = 0;
            return;
        }
        child1 = new PackNode(x, y, w, split);
        child2 = new PackNode(x, y + split, w, h - split);
    }
    child1->reserve(tx, ty, tw, th);
    child2->reserve(tx, ty, tw, th);
    available = max(child1->available, child2->available);
}

#define RH_MAXSPLITS 4
#define RH_MAXGRID 64

static GLuint rhtex[8] = { 0, 0, 0, 0, 0, 0, 0, 0 }, rhrb[4] = { 0, 0, 0, 0 }, rhfbo = 0;
uint rhclearmasks[2][RH_MAXSPLITS][(RH_MAXGRID+2+31)/32];
GLuint rsmdepthtex = 0, rsmcolortex = 0, rsmnormaltex = 0, rsmfbo = 0;

extern int rhrect, rhgrid, rhsplits, rhborder, rhprec, rhtaps, rhcache, rhforce, rsmprec, rsmdepthprec, rsmsize;

static Shader *radiancehintsshader = NULL;
Shader *rsmworldshader = NULL;

Shader *loadradiancehintsshader()
{
    defformatstring(name, "radiancehints%d", rhtaps);
    return generateshader(name, "radiancehintsshader %d", rhtaps);
}

void loadrhshaders()
{
    if(rhborder) useshaderbyname("radiancehintsborder");
    if(rhcache) useshaderbyname("radiancehintscached");
    useshaderbyname("radiancehintsdisable");
    radiancehintsshader = loadradiancehintsshader();
    rsmworldshader = useshaderbyname("rsmworld");
    useshaderbyname("rsmsky");
}

void clearrhshaders()
{
    radiancehintsshader = NULL;
    rsmworldshader = NULL;
}

void setupradiancehints()
{
    GLenum rhformat = hasTF && rhprec >= 1 ? GL_RGBA16F : GL_RGBA8;

    loopi(!rhrect && rhcache ? 8 : 4)
    {
        if(!rhtex[i]) glGenTextures(1, &rhtex[i]);
        create3dtexture(rhtex[i], rhgrid+2*rhborder, rhgrid+2*rhborder, (rhgrid+2*rhborder)*rhsplits, NULL, 7, 1, rhformat);
        if(rhborder)
        {
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_BORDER);
            GLfloat border[4] = { 0.5f, 0.5f, 0.5f, 0 };
            glTexParameterfv(GL_TEXTURE_3D, GL_TEXTURE_BORDER_COLOR, border);
        }
    }

    if(!rhfbo) glGenFramebuffers_(1, &rhfbo);
    glBindFramebuffer_(GL_FRAMEBUFFER, rhfbo);

    if(rhrect) loopi(4)
    {
        if(!rhrb[i]) glGenRenderbuffers_(1, &rhrb[i]);
        glBindRenderbuffer_(GL_RENDERBUFFER, rhrb[i]);
        glRenderbufferStorage_(GL_RENDERBUFFER, rhformat, (rhgrid + 2*rhborder)*(rhgrid + 2*rhborder), (rhgrid + 2*rhborder)*rhsplits);
        glBindRenderbuffer_(GL_RENDERBUFFER, 0);
        glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_RENDERBUFFER, rhrb[i]);
    }
    else loopi(4) glFramebufferTexture3D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_3D, rhtex[i], 0, 0);

    static const GLenum drawbufs[4] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3 };
    glDrawBuffers_(4, drawbufs);

    if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        fatal("failed allocating radiance hints buffer!");

    if(!rsmdepthtex) glGenTextures(1, &rsmdepthtex);
    if(!rsmcolortex) glGenTextures(1, &rsmcolortex);
    if(!rsmnormaltex) glGenTextures(1, &rsmnormaltex);

    if(!rsmfbo) glGenFramebuffers_(1, &rsmfbo);

    glBindFramebuffer_(GL_FRAMEBUFFER, rsmfbo);

    GLenum rsmformat = gethdrformat(rsmprec, GL_RGBA8);

    createtexture(rsmdepthtex, rsmsize, rsmsize, NULL, 3, 0,
                  rsmdepthprec > 1 ? GL_DEPTH_COMPONENT32 : (rsmdepthprec ? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT16), GL_TEXTURE_RECTANGLE);
    createtexture(rsmcolortex, rsmsize, rsmsize, NULL, 3, 0, rsmformat, GL_TEXTURE_RECTANGLE);
    createtexture(rsmnormaltex, rsmsize, rsmsize, NULL, 3, 0, rsmformat, GL_TEXTURE_RECTANGLE);

    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_RECTANGLE, rsmdepthtex, 0);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, rsmcolortex, 0);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_RECTANGLE, rsmnormaltex, 0);

    glDrawBuffers_(2, drawbufs);

    if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        fatal("failed allocating RSM buffer!");

    glBindFramebuffer_(GL_FRAMEBUFFER, 0);

    loadrhshaders();

    clearradiancehintscache();
}

void cleanupradiancehints()
{
    clearradiancehintscache();

    loopi(8) if(rhtex[i]) { glDeleteTextures(1, &rhtex[i]); rhtex[i] = 0; }
    loopi(4) if(rhrb[i]) { glDeleteRenderbuffers_(1, &rhrb[i]); rhrb[i] = 0; }
    if(rhfbo) { glDeleteFramebuffers_(1, &rhfbo); rhfbo = 0; }
    if(rsmdepthtex) { glDeleteTextures(1, &rsmdepthtex); rsmdepthtex = 0; }
    if(rsmcolortex) { glDeleteTextures(1, &rsmcolortex); rsmcolortex = 0; }
    if(rsmnormaltex) { glDeleteTextures(1, &rsmnormaltex); rsmnormaltex = 0; }
    if(rsmfbo) { glDeleteFramebuffers_(1, &rsmfbo); rsmfbo = 0; }

    clearrhshaders();
}

VARF(rhrect, 0, 0, 1, cleanupradiancehints());
VARF(rhsplits, 1, 2, RH_MAXSPLITS, { cleardeferredlightshaders(); cleanupradiancehints(); });
VARF(rhborder, 0, 1, 1, cleanupradiancehints());
VARF(rsmsize, 64, 384, 2048, cleanupradiancehints());
VARF(rhnearplane, 1, 1, 16, clearradiancehintscache());
VARF(rhfarplane, 64, 1024, 16384, clearradiancehintscache());
FVARF(rsmpradiustweak, 1e-3f, 1, 1e3f, clearradiancehintscache());
FVARF(rhpradiustweak, 1e-3f, 1, 1e3f, clearradiancehintscache());
FVARF(rsmdepthrange, 0, 1024, 1e6f, clearradiancehintscache());
FVARF(rsmdepthmargin, 0, 0.1f, 1e3f, clearradiancehintscache());
VARFP(rhprec, 0, 0, 1, cleanupradiancehints());
VARFP(rsmprec, 0, 0, 3, cleanupradiancehints());
VARFP(rsmdepthprec, 0, 0, 2, cleanupradiancehints());
FVAR(rhnudge, 0, 0.5f, 4);
FVARF(rhworldbias, 0, 0.5f, 10, clearradiancehintscache());
FVARF(rhsplitweight, 0.20f, 0.6f, 0.95f, clearradiancehintscache());
VARF(rhgrid, 3, 27, RH_MAXGRID, cleanupradiancehints());
FVARF(rsmspread, 0, 0.15f, 1, clearradiancehintscache());
VAR(rhclipgrid, 0, 1, 1);
VARF(rhcache, 0, 1, 1, cleanupradiancehints());
VARF(rhforce, 0, 0, 1, cleanupradiancehints());
VAR(rsmcull, 0, 1, 1);
VARFP(rhtaps, 0, 20, 32, cleanupradiancehints());
VAR(rhdyntex, 0, 0, 1);
VAR(rhdynmm, 0, 0, 1);
VARFR(gidist, 0, 384, 1024, { clearradiancehintscache(); cleardeferredlightshaders(); if(!gidist) cleanupradiancehints(); });
FVARFR(giscale, 0, 1.5f, 1e3f, { cleardeferredlightshaders(); if(!giscale) cleanupradiancehints(); });
VARFP(gi, 0, 1, 1, { cleardeferredlightshaders(); cleanupradiancehints(); });

VAR(debugrsm, 0, 0, 2);
void viewrsm()
{
    int w = min(hudw, hudh)/2, h = (w*hudh)/hudw, x = hudw-w, y = hudh-h;
    if(!setdebugshader("hudrect")) return;
    gle::colorf(1, 1, 1);
    glBindTexture(GL_TEXTURE_RECTANGLE, debugrsm == 2 ? rsmnormaltex : rsmcolortex);
    debugquad(x, y, w, h, 0, 0, rsmsize, rsmsize);
}

VAR(debugrh, -1, 0, RH_MAXSPLITS*(RH_MAXGRID + 2));
void viewrh()
{
    int w = min(hudw, hudh)/2, h = (w*hudh)/hudw, x = hudw-w, y = hudh-h;
    gle::colorf(1, 1, 1);
    if(debugrh < 0 && rhrect)
    {
        if(!setdebugshader("hudrect")) return;
        glBindTexture(GL_TEXTURE_RECTANGLE, rhtex[5]);
        float tw = (rhgrid+2*rhborder)*(rhgrid+2*rhborder), th = (rhgrid+2*rhborder)*rhsplits;
        gle::defvertex(2);
        gle::deftexcoord0(2);
        gle::begin(GL_TRIANGLE_STRIP);
        gle::attribf(x,   y);   gle::attribf(0,  0);
        gle::attribf(x+w, y);   gle::attribf(tw, 0);
        gle::attribf(x,   y+h); gle::attribf(0,  th);
        gle::attribf(x+w, y+h); gle::attribf(tw, th);
        gle::end();
    }
    else
    {
        if(!setdebugshader("hud3d")) return;
        glBindTexture(GL_TEXTURE_3D, rhtex[1]);
        float z = (max(debugrh, 1)-1+0.5f)/float((rhgrid+2*rhborder)*rhsplits);
        gle::defvertex(2);
        gle::deftexcoord0(3);
        gle::begin(GL_TRIANGLE_STRIP);
        gle::attribf(x,   y);   gle::attribf(0, 0, z);
        gle::attribf(x+w, y);   gle::attribf(1, 0, z);
        gle::attribf(x,   y+h); gle::attribf(0, 1, z);
        gle::attribf(x+w, y+h); gle::attribf(1, 1, z);
        gle::end();
    }
}

static PackNode shadowatlaspacker(0, 0, SHADOWATLAS_SIZE, SHADOWATLAS_SIZE);

extern int smminradius;

struct shadowcachekey
{
    vec o;
    float radius;
    vec dir;
    int spot, ent;

    shadowcachekey() {}
    shadowcachekey(const lightinfo &l) : o(l.o), radius(l.radius), dir(l.dir), spot(l.spot), ent(l.ent) {}
};

static inline uint hthash(const shadowcachekey &k)
{
    return hthash(k.o);
}

static inline bool htcmp(const shadowcachekey &x, const shadowcachekey &y)
{
    return x.o == y.o && x.radius == y.radius && x.dir == y.dir && x.spot == y.spot && x.ent == y.ent;
}

struct shadowcacheval
{
    ushort x, y, size;
    uchar sidemask, transparent;
    float vsmsigma;
    renderer::hmm::shadowstate hmmstate;

    shadowcacheval() {}
    shadowcacheval(const shadowmapinfo &sm)
        : x(sm.x), y(sm.y), size(sm.size), sidemask(sm.sidemask), transparent(sm.transparent), vsmsigma(sm.vsmsigma), hmmstate(sm.hmmstate)
    {
    }
};

struct shadowcache : hashtable<shadowcachekey, shadowcacheval>
{
    shadowcache() : hashtable<shadowcachekey, shadowcacheval>(256) {}

    void reset()
    {
        clear();
    }
};

extern int smcache, smalphaprec;

#define SHADOWCACHE_EVICT 2

static GLuint shadowatlastex = 0, shadowatlasfbo = 0;
static GLuint shadowcolortex = 0, shadowblanktex = 0;
static GLuint shadowfiltertex = 0, shadowfilterfbo = 0;

static GLuint localvsmtex = 0, localvsmfbo = 0, localvsmscratch[2] = {}, localvsmscratchfbo[2] = {};
static Shader *localvsmprepare = NULL, *localvsmblur = NULL;
static int localvsmdivisor = 2, localvsmscratchsize = 0;
static bool localvsmfailed = false;
static constexpr int LOCAL_VSM_RADIUS = 6;

struct localvsmupdate
{
    int map;
    float sigma;
};

static vector<localvsmupdate> localvsmupdates;

static int localvsmsize(const shadowmapinfo &sm, bool spot)
{
    // Round down within the depth allocation. Even unaligned neighboring depth tiles cannot overlap here.
    return (spot ? sm.size : 2*sm.size) / localvsmdivisor;
}

vec4 localshadowmomentparams(const shadowmapinfo &sm, bool spot)
{
    const float inset = max(0.5f*sm.size - 1.0f, 0.0f);
    if(sm.vsmsigma <= 0) return vec4(0, 0, 0, inset);
    const float halfsize = 0.5f * localvsmsize(sm, spot);
    return vec4(sm.x/localvsmdivisor + halfsize, sm.y/localvsmdivisor + halfsize, halfsize - 1.0f, inset);
}


static float localshadowextent(const lightinfo &l)
{
    if(l.ent < 0) return 0;
    const extentity &e = *entities::getents()[l.ent];
    const lightshape &shape = e.emitter;
    using namespace renderer::lighting;
    if(l.spot) return spotemissionradius(e);
    if(mappoint(e)) return pointemissionradius(e);
    if(shape.type == LIGHT_RECTANGLE) return 0.5f * vec2(shape.width, shape.height).magnitude();
    if(shape.type == LIGHT_CAPSULE) return shape.radius + 0.5f * shape.width;
    return shape.type == LIGHT_DISK ? shape.radius : 0.0f;
}

static inline void calclocalshadowprojection(const lightinfo &l, lightshaderparams &p)
{
    if(l.shadowmap >= 0)
    {
        shadowmapinfo &sm = shadowmaps[l.shadowmap];
        float smnearclip = SQRT3 / l.radius, smfarclip = SQRT3,
              bias = (smfilter > 2 || shadowatlaspacker.w > SHADOWATLAS_SIZE ? smbias2 : smbias) *
                     (smcullside ? 1 : -1) * smnearclip * (1024.0f / sm.size);
        int border = smfilter > 2 ? smborder2 : smborder;
        if(l.spot > 0)
        {
            p.shadow = vec4(
                -0.5f * sm.size * cotan360(l.spot),
                (-smnearclip * smfarclip / (smfarclip - smnearclip) - 0.5f*bias),
                1 / (1 + fabs(l.dir.z)),
                0.5f + 0.5f * (smfarclip + smnearclip) / (smfarclip - smnearclip));
        }
        else
        {
            p.shadow = vec4(
                -0.5f * (sm.size - border),
                -smnearclip * smfarclip / (smfarclip - smnearclip) - 0.5f*bias,
                sm.size,
                0.5f + 0.5f * (smfarclip + smnearclip) / (smfarclip - smnearclip));
        }
        const float halfsize = 0.5f * sm.size;
        p.shadowoffset = vec2(sm.x + halfsize, sm.y + halfsize);
    }
}

void calclightparams(const lightinfo &l, lightshaderparams &p)
{
    lightshape shape;
    float sidedness = 0.0f;
    // The raster lighting model uses the center for attached spotlights.
    if(localshapes && l.ent >= 0 && !l.spot)
    {
        const extentity &e = *entities::getents()[l.ent];
        shape = e.emitter;
        if(renderer::lighting::maparea(e)) sidedness = shape.twosided ? -1.0f : 1.0f;
    }
    vec x(1, 0, 0), y(0, 1, 0);
    if(shape.type >= LIGHT_DISK) shape.axes(x, y);
    p.emitter = vec4(shape.type, shape.radius/l.radius, shape.width*0.5f/l.radius, shape.height*0.5f/l.radius);
    p.emitterx = vec4(x, sidedness);
    p.emittery = vec4(y, 0);
    p.attenuation = vec4(l.attenuation.exponent, l.attenuation.mindistance/l.radius, l.attenuation.edge, localattenuation && l.attenuation.enabled);
    p.position = vec4(l.o, 1).div(l.radius);
    if(glslversion >= 130)
    {
        using namespace renderer::lighting;
        // The raster color uniforms already include animated intensity and HDR scaling.
        if(l.ent >= 0) p.physical = makemaplight(*entities::getents()[l.ent], 0, l.o, 1, false);
        else
        {
            p.physical = makelight(0, l.spot ? SPOT : renderer::lighting::POINT, ENABLED | DELTA, vec(1, 1, 1), 1);
            const float range2 = l.radius*l.radius;
            p.physical.shapeInner[2] = 1.0f/max(range2, 1e-8f);
            if(l.spot) setspotcone(p.physical, l.dir, l.spot);
        }
    }
    const float colorscale = 2*ldrscaleb*locallightscale;
    p.color = vec4(vec(l.color).mul(colorscale), l.nospec() ? 0 : 1);
    p.secondary = vec4(vec(l.secondarycolor).mul(colorscale), l.secondaryradius/l.radius);
    if(l.spot > 0) p.spot = vec4(vec(l.dir).neg(), 1/(1 - cos360(l.spot)));
    calclocalshadowprojection(l, p);
}

static GLuint csmpcsssampler = 0;
static GLuint reflectionshadowsampler = 0;
GLenum shadowatlastarget = GL_NONE;
static vector<uint> shadowcolorclears, shadowcolorblurs;
static int smalign = 0;
static shadowcache shadowcache;
static bool shadowcachefull = false;
static int evictshadowcache = 0;
Shader *smalphaworldshader = NULL;

void loadsmshaders()
{
    if(smalpha && alphashadow)
    {
        smalphaworldshader = useshaderbyname("smalphaworld");
        useshaderbyname("smmaterial");
        if(smfilter)
        {
            useshaderbyname("smalphaclear");
            useshaderbyname(usegatherforsm() ? "smalphablur2d" : "smalphablurrect");
        }
    }
}

void clearsmshaders()
{
    smalphaworldshader = localvsmprepare = localvsmblur = NULL;
}

VAR(debugshadowatlas, 0, 0, 3);
void viewshadowatlas()
{
    bool color = debugshadowatlas > 1 && shadowcolortex && (debugshadowatlas <= 2 || shadowfiltertex);
    int w = min(hudw, hudh)/2, h = (w*hudh)/hudw, x = hudw-w, y = hudh-h;
    float tw = 1, th = 1;
    if((color && debugshadowatlas > 2) || shadowatlastarget == GL_TEXTURE_RECTANGLE)
    {
        tw = shadowatlaspacker.w;
        th = shadowatlaspacker.h;
        if(debugshadowatlas > 2) { tw /= 2; th /= 2; }
        if(!setdebugshader("hudrect")) return;
    }
    else hudshader->set();
    gle::colorf(1, 1, 1);
    if(color)
    {
        if(debugshadowatlas > 2) glBindTexture(GL_TEXTURE_RECTANGLE, shadowcolortex);
        else glBindTexture(shadowatlastarget, shadowcolortex);
    }
    else
    {
        glBindTexture(shadowatlastarget, shadowatlastex);
        if(usesmcomparemode()) setsmnoncomparemode();
    }
    debugquad(x, y, w, h, 0, 0, tw, th);
    if(!color && usesmcomparemode()) setsmcomparemode();
}

extern int smdepthprec, smsize;

void setupshadowatlas()
{
    int size = min((1<<smsize), hwtexsize);
    shadowatlaspacker.resize(size, size);
    localvsmdivisor = max(2, (size + 2047)/2048);

    if(!shadowatlastex) glGenTextures(1, &shadowatlastex);

    shadowatlastarget = usegatherforsm() ? GL_TEXTURE_2D : GL_TEXTURE_RECTANGLE;
    createtexture(shadowatlastex, shadowatlaspacker.w, shadowatlaspacker.h, NULL, 3, 1,
                  smdepthprec > 1 ? GL_DEPTH_COMPONENT32 : (smdepthprec ? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT16), shadowatlastarget);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);

    smalign = 0;
    if(smalpha && alphashadow)
    {
        if(!shadowcolortex) glGenTextures(1, &shadowcolortex);

        GLenum colcomp = smalphaprec > 1 ? GL_RGB10 : (smalphaprec ? (hasES2 ? GL_RGB565 : GL_RGB5) : GL_R3_G3_B2);
        createtexture(shadowcolortex, shadowatlaspacker.w, shadowatlaspacker.h, NULL, 3, 1, colcomp, shadowatlastarget);

        if(!shadowblanktex) glGenTextures(1, &shadowblanktex);
        static const uchar blank[4] = {255, 255, 255, 255};
        createtexture(shadowblanktex, 1, 1, blank, 3, 1, GL_RGB, GL_TEXTURE_RECTANGLE);

        if(smfilter)
        {
            smalign = 1;

            if(!shadowfiltertex) glGenTextures(1, &shadowfiltertex);
            createtexture(shadowfiltertex, shadowatlaspacker.w/2, shadowatlaspacker.h/2, NULL, 3, 1, colcomp, GL_TEXTURE_RECTANGLE);

            if(!shadowfilterfbo) glGenFramebuffers_(1, &shadowfilterfbo);
            glBindFramebuffer_(GL_FRAMEBUFFER, shadowfilterfbo);
            glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, shadowfiltertex, 0);

            if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                fatal("Failed allocating shadow filter buffer!");
        }
    }

    if(!shadowatlasfbo) glGenFramebuffers_(1, &shadowatlasfbo);

    glBindFramebuffer_(GL_FRAMEBUFFER, shadowatlasfbo);

    if(shadowcolortex) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, shadowatlastarget, shadowcolortex, 0);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, shadowatlastarget, shadowatlastex, 0);

    if(!shadowcolortex) glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);

    if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        fatal("failed allocating shadow atlas!");

    glBindFramebuffer_(GL_FRAMEBUFFER, 0);

    loadsmshaders();
}

void cleanupshadowatlas()
{
    if(csmpcsssampler) { glDeleteSamplers_(1, &csmpcsssampler); csmpcsssampler = 0; }
    if(reflectionshadowsampler) { glDeleteSamplers_(1, &reflectionshadowsampler); reflectionshadowsampler = 0; }
    if(shadowatlastex) { glDeleteTextures(1, &shadowatlastex); shadowatlastex = 0; }
    if(shadowcolortex) { glDeleteTextures(1, &shadowcolortex); shadowcolortex = 0; }
    if(shadowblanktex) { glDeleteTextures(1, &shadowblanktex); shadowblanktex = 0; }
    if(shadowatlasfbo) { glDeleteFramebuffers_(1, &shadowatlasfbo); shadowatlasfbo = 0; }
    if(shadowfiltertex) { glDeleteTextures(1, &shadowfiltertex); shadowfiltertex = 0; }
    if(shadowfilterfbo) { glDeleteFramebuffers_(1, &shadowfilterfbo); shadowfilterfbo = 0; }
    if(localvsmtex) { glDeleteTextures(1, &localvsmtex); localvsmtex = 0; }
    if(localvsmfbo) { glDeleteFramebuffers_(1, &localvsmfbo); localvsmfbo = 0; }
    loopi(2)
    {
        if(localvsmscratch[i]) { glDeleteTextures(1, &localvsmscratch[i]); localvsmscratch[i] = 0; }
        if(localvsmscratchfbo[i]) { glDeleteFramebuffers_(1, &localvsmscratchfbo[i]); localvsmscratchfbo[i] = 0; }
    }
    localvsmscratchsize = 0;
    localvsmfailed = false;
    clearshadowcache();
    clearsmshaders();
}

const matrix4 cubeshadowviewmatrix[6] =
{
    // sign-preserving cubemap projections
    matrix4(vec(0, 0, 1), vec(0, 1, 0), vec(-1, 0, 0)), // +X
    matrix4(vec(0, 0, 1), vec(0, 1, 0), vec( 1, 0, 0)), // -X
    matrix4(vec(1, 0, 0), vec(0, 0, 1), vec(0, -1, 0)), // +Y
    matrix4(vec(1, 0, 0), vec(0, 0, 1), vec(0,  1, 0)), // -Y
    matrix4(vec(1, 0, 0), vec(0, 1, 0), vec(0, 0, -1)), // +Z
    matrix4(vec(1, 0, 0), vec(0, 1, 0), vec(0, 0,  1))  // -Z
};

FVAR(smpolyfactor, -1e3f, 1, 1e3f);
FVAR(smpolyoffset, -1e3f, 0, 1e3f);
FVAR(smbias, -1e6f, 0.01f, 1e6f);
FVAR(smpolyfactor2, -1e3f, 1.5f, 1e3f);
FVAR(smpolyoffset2, -1e3f, 0, 1e3f);
FVAR(smbias2, -1e6f, 0.03f, 1e6f);
FVAR(smprec, 1e-3f, 1, 1e3f);
FVAR(smcubeprec, 1e-3f, 1, 1e3f);
FVAR(smspotprec, 1e-3f, 1, 1e3f);

VARFP(smsize, 10, 12, 14, cleanupshadowatlas());
VARFP(smdepthprec, 0, 0, 2, cleanupshadowatlas());
VAR(smsidecull, 0, 1, 1);
VAR(smviscull, 0, 1, 1);
VAR(smborder, 0, 3, 16);
VAR(smborder2, 0, 4, 16);
VAR(smminradius, 0, 16, 10000);
VAR(smminsize, 1, 96, 1024);
VARP(smmaxsize, 1, 384, 1024);
//VAR(smmaxsize, 1, 4096, 4096);
VAR(smused, 1, 0, 0);
VAR(smquery, 0, 1, 1);
VARF(smcullside, 0, 1, 1, cleanupshadowatlas());
VARF(smcache, 0, 1, 2, cleanupshadowatlas());
VARFP(smfilter, 0, 2, 3, { cleardeferredlightshaders(); cleanupshadowatlas(); cleanupvolumetric(); });
VARFP(smgather, 0, 0, 1, { cleardeferredlightshaders(); cleanupshadowatlas(); cleanupvolumetric(); });
VAR(smnoshadow, 0, 0, 1);
VARP(smdynshadow, 0, 1, 1);
VARF(smalpha, 0, 2, 2, { cleardeferredlightshaders(); cleanupshadowatlas(); });
VARFP(smalphaprec, 0, 0, 2, cleanupshadowatlas());
VAR(lightshadowmeshused, 1, 0, 0);
VAR(lightshadowfaces, 1, 0, 0);
VARFP(alphashadow, 0, 1, 2, { cleardeferredlightshaders(); cleanupshadowatlas(); });
FVARFR(alphashadowscale, 0, 1, 2, clearshadowcache());
FVAR(avatarshadowdist, 0, 12, 100);
FVAR(avatarshadowbias, 0, 8, 100);

int shadowmapping = 0;

vector<shadowmapinfo> shadowmaps;

void clearshadowcache()
{
    shadowmaps.setsize(0);
    localvsmupdates.setsize(0);

    clearradiancehintscache();
    clearshadowmeshes();
}

static shadowmapinfo *addshadowmap(ushort x, ushort y, int size, int &idx, int light = -1, shadowcacheval *cached = NULL)
{
    idx = shadowmaps.length();
    shadowmapinfo *sm = &shadowmaps.add();
    sm->x = x;
    sm->y = y;
    sm->size = size;
    sm->light = light;
    sm->sidemask = 0;
    sm->transparent = 0;
    sm->cacheable = 1;
    sm->vsmsigma = 0;
    sm->cached = cached;
    return sm;
}

#define CSM_MAXSPLITS 8

VARFP(csmmaxsize, 256, 768, 2048, clearshadowcache());
VARFP(csmsplits, 1, 3, CSM_MAXSPLITS, { cleardeferredlightshaders(); clearshadowcache(); });
FVAR(csmsplitweight, 0.20f, 0.75f, 0.95f);
VARF(csmshadowmap, 0, 1, 1, { cleardeferredlightshaders(); clearshadowcache(); });

VARFP(csmpcss, 0, 0, 1, cleardeferredlightshaders());
VARFP(csmpcssquality, 0, 1, 2, cleardeferredlightshaders());
VARP(csmpcssblockers, 1, 12, 32);
VARP(csmpcsssamples, 1, 16, 64);
FVARP(csmpcssdist, 0, 512, 16384);
FVARP(csmpcssfade, 0.01f, 1, 1);
FVARP(csmpcssminradius, 0, 0, 128);
FVARP(csmpcssmaxradius, 0, 8, 128);
FVARP(csmpcsssoftness, 0, 1, 16);
FVARP(csmpcsscascadescale, 0, 0.5f, 1);

extern float atmosundisksize, atmomoonsize, atmoalpha;

bool usecsmpcss()
{
    return csmpcss && glGenSamplers_ && glDeleteSamplers_ && glBindSampler_ && glSamplerParameteri_;
}

// cascaded shadow maps
struct cascadedshadowmap
{
    struct splitinfo
    {
        float nearplane;     // split distance to near plane
        float farplane;      // split distance to farplane
        matrix4 proj;      // one projection per split
        vec scale, offset;   // scale and offset of the projection
        int idx;             // shadowmapinfo indices
        vec center, bounds;  // max extents of shadowmap in sunlight model space
        plane cull[4];       // world space culling planes of the split's projected sides
    };
    matrix4 model;                // model view is shared by all splits
    splitinfo splits[CSM_MAXSPLITS]; // per-split parameters
    vec lightview;                  // view vector for light
    int rendered;
    bool setup();                   // insert shadowmaps for each split frustum if there is sunlight
    void updatesplitdist();         // compute split frustum distances
    void getmodelmatrix();          // compute the shared model matrix
    void getprojmatrix();           // compute each cropped projection matrix
    void gencullplanes();           // generate culling planes for the mvp matrix
    void bindparams();              // bind any shader params necessary for lighting
};

bool cascadedshadowmap::setup()
{
    bool localshadows = false;
    if(!smnoshadow) loopv(lightorder)
    {
        if(lights[lightorder[i]].noshadow()) continue;
        localshadows = true;
        break;
    }

    // Fit the requested splits into a grid, leaving a continuous band for local cube maps.
    const int height = localshadows ? shadowatlaspacker.h/2 : shadowatlaspacker.h;
    int capacity = 0;
    for(int rows = 1; rows <= csmsplits; ++rows)
    {
        const int columns = (csmsplits + rows - 1)/rows;
        capacity = max(capacity, min(shadowatlaspacker.w/columns, height/rows));
    }
    const int requested = (csmmaxsize*shadowatlaspacker.w/SHADOWATLAS_SIZE + smalign)&~smalign;
    const int size = min(requested, capacity&~smalign);
    const int border = smfilter > 2 ? smborder2 : smborder;
    const int minsize = max(2*border + 2, min(size, 64));
    int allocated = 0;
    // Cached local maps can fragment the atlas. Preserve long-range coverage first.
    for(int i = csmsplits - 1; i >= 0; --i)
    {
        int &index = splits[i].idx;
        index = -1;
        for(int tilesize = size; tilesize >= minsize; tilesize = max(minsize, (tilesize/2)&~smalign))
        {
            ushort x = USHRT_MAX, y = USHRT_MAX;
            if(shadowatlaspacker.insert(x, y, tilesize, tilesize))
            {
                addshadowmap(x, y, tilesize, index);
                ++allocated;
                break;
            }
            if(tilesize == minsize) break;
        }
    }
    if(allocated < csmsplits && smcache) shadowcachefull = true;
    if(!allocated) return false;
    getmodelmatrix();
    getprojmatrix();
    gencullplanes();
    return true;
}

VAR(csmnearplane, 1, 1, 16);
VAR(csmfarplane, 64, 1024, 16384);
FVAR(csmpradiustweak, 1e-3f, 1, 1e3f);
FVAR(csmdepthrange, 0, 1024, 1e6f);
FVAR(csmdepthmargin, 0, 0.1f, 1e3f);
FVAR(csmpolyfactor, -1e3f, 2, 1e3f);
FVAR(csmpolyoffset, -1e4f, 0, 1e4f);
FVAR(csmbias, -1e6f, 1e-4f, 1e6f);
FVAR(csmpolyfactor2, -1e3f, 3, 1e3f);
FVAR(csmpolyoffset2, -1e4f, 0, 1e4f);
FVAR(csmbias2, -1e16f, 0.0015, 1e6f);
VAR(csmcull, 0, 1, 1);

void cascadedshadowmap::updatesplitdist()
{
    float lambda = csmsplitweight, nd = csmnearplane, fd = csmfarplane, ratio = fd/nd;
    splits[0].nearplane = nd;
    for(int i = 1; i < csmsplits; ++i)
    {
        float si = i / float(csmsplits);
        splits[i].nearplane = lambda*(nd*pow(ratio, si)) + (1-lambda)*(nd + (fd - nd)*si);
        splits[i-1].farplane = splits[i].nearplane * 1.005f;
    }
    splits[csmsplits-1].farplane = fd;
}

void cascadedshadowmap::getmodelmatrix()
{
    model = viewmatrix;
    model.rotate_around_x(getdirectionallightpitch()*RAD);
    model.rotate_around_z((180 - getdirectionallightyaw())*RAD);
}

void cascadedshadowmap::getprojmatrix()
{
    lightview = vec(getdirectionallightdir()).neg();

    // compute the split frustums
    updatesplitdist();

    // find z extent
    float displacementmargin = renderer::hmm::displacementmargin();
    float minz = lightview.project_bb(worldmin, worldmax) - displacementmargin,
          maxz = lightview.project_bb(worldmax, worldmin) + displacementmargin,
          zmargin = max((maxz - minz)*csmdepthmargin, 0.5f*(csmdepthrange - (maxz - minz)));
    minz -= zmargin;
    maxz += zmargin;

    // compute each split projection matrix
    loopi(csmsplits)
    {
        splitinfo &split = splits[i];
        if(split.idx < 0) continue;
        const shadowmapinfo &sm = shadowmaps[split.idx];

        vec c;
        float radius = calcfrustumboundsphere(split.nearplane, split.farplane, camera1->o, camdir, c);

        // compute the projected bounding box of the sphere
        vec tc;
        model.transform(c, tc);
        int border = smfilter > 2 ? smborder2 : smborder;
        const float pradius = ceil(radius * csmpradiustweak + displacementmargin) + smalign,
                    step = (2*pradius) / (sm.size - 2*border);
        vec2 offset = vec2(tc).sub(pradius).div(step*(1+smalign));
        offset.x = floor(offset.x)*(1+smalign);
        offset.y = floor(offset.y)*(1+smalign);
        split.center = vec(vec2(offset).mul(step).add(pradius), -0.5f*(minz + maxz));
        split.bounds = vec(pradius, pradius, 0.5f*(maxz - minz));

        // modify mvp with a scale and offset
        // now compute the update model view matrix for this split
        split.scale = vec(1/step, 1/step, -1/(maxz - minz));
        split.offset = vec(border - offset.x, border - offset.y, -minz/(maxz - minz));

        split.proj.identity();
        split.proj.settranslation(2*split.offset.x/sm.size - 1, 2*split.offset.y/sm.size - 1, 2*split.offset.z - 1);
        split.proj.setscale(2*split.scale.x/sm.size, 2*split.scale.y/sm.size, 2*split.scale.z);
    }
}

void cascadedshadowmap::gencullplanes()
{
    loopi(csmsplits)
    {
        splitinfo &split = splits[i];
        matrix4 mvp;
        mvp.mul(split.proj, model);
        vec4 px = mvp.rowx(), py = mvp.rowy(), pw = mvp.roww();
        split.cull[0] = plane(vec4(pw).add(px)).normalize(); // left plane
        split.cull[1] = plane(vec4(pw).sub(px)).normalize(); // right plane
        split.cull[2] = plane(vec4(pw).add(py)).normalize(); // bottom plane
        split.cull[3] = plane(vec4(pw).sub(py)).normalize(); // top plane
    }
}

void cascadedshadowmap::bindparams()
{
    GLOBALPARAM(csmmatrix, matrix3(model));

    static GlobalShaderParam csmtc("csmtc"), csmoffset("csmoffset");
    vec4 *csmtcv = csmtc.reserve<vec4>(csmsplits);
    vec *csmoffsetv = csmoffset.reserve<vec>(csmsplits);
    const splitinfo *depthsplit = NULL;
    loopi(csmsplits)
    {
        const splitinfo &split = splits[i];
        if(split.idx < 0)
        {
            csmtcv[i] = vec4(0, 0, 0, -1);
            csmoffsetv[i] = vec(0, 0, 0);
            continue;
        }
        if(!depthsplit) depthsplit = &split;
        const shadowmapinfo &sm = shadowmaps[split.idx];

        csmtcv[i] = vec4(vec2(split.center).mul(-split.scale.x), split.scale.x, split.bounds.x*split.scale.x);

        const float bias = (smfilter > 2 ? csmbias2 : csmbias) * (-512.0f / sm.size) * (split.farplane - split.nearplane) /
                           (splits[0].farplane - splits[0].nearplane);
        csmoffsetv[i] = vec(sm.x, sm.y, 0.5f + bias).add2(0.5f*sm.size);
    }
    if(!depthsplit) return;
    GLOBALPARAMF(csmz, depthsplit->center.z*-depthsplit->scale.z, depthsplit->scale.z);
    if(usecsmpcss())
    {
        const float radius = renderer::lighting::lightingsunangularradius*RAD;
        const float halfsine = sinf(0.5f*radius);
        GLOBALPARAMF(csmpcssangular, 2.0f*halfsine*halfsine);
        const float angularslope = csmpcsssoftness > 0 ? sinf(radius)/max(cosf(radius), 1e-4f) : 0;
        GLOBALPARAMF(csmpcssparams, angularslope, csmpcssminradius,
                     csmpcssmaxradius, 1.0f/max(fabsf(depthsplit->scale.z), 1e-12f));
        GLOBALPARAMF(csmpcssdistance, csmpcssdist, 1.0f/max(csmpcssdist*csmpcssfade, 1e-4f), csmpcsscascadescale);
        GLOBALPARAMF(csmpcsscounts, csmpcssblockers, csmpcsssamples);
        vec4 moondisk;
        float visibility = getdirectionallightvisibility(&moondisk);
        vec moonoffset;
        model.transformnormal(vec(moondisk), moonoffset);
        // w = 0 bypasses the mask; w = -1 skips shadow work during totality.
        GLOBALPARAMF(csmpcsseclipse, moonoffset.x, moonoffset.y, moondisk.w*moondisk.w,
                     visibility <= 0.0f ? -1.0f : (moondisk.w > 0.0f ? atmoalpha : 0.0f));
    }
}

cascadedshadowmap csm;

int renderedcsmstate()
{
    return csm.rendered;
}

void collectparticlesunshadows()
{
    loopi(csmsplits) if(csm.rendered && csm.splits[i].idx >= 0)
    {
        const cascadedshadowmap::splitinfo &split = csm.splits[i];
        renderer::particles::addsunshadow(i, matrix3(csm.model), split.center, split.bounds);
    }
}

int calcbbcsmsplits(const ivec &bbmin, const ivec &bbmax)
{
    int mask = (1<<csmsplits)-1;
    if(!csmcull) return mask;
    loopi(csmsplits)
    {
        const cascadedshadowmap::splitinfo &split = csm.splits[i];
        if(split.idx < 0) { mask &= ~(1<<i); continue; }
        int k;
        for(k = 0; k < 4; k++)
        {
            const plane &p = split.cull[k];
            ivec omin, omax;
            if(p.x > 0) { omin.x = bbmin.x; omax.x = bbmax.x; } else { omin.x = bbmax.x; omax.x = bbmin.x; }
            if(p.y > 0) { omin.y = bbmin.y; omax.y = bbmax.y; } else { omin.y = bbmax.y; omax.y = bbmin.y; }
            if(p.z > 0) { omin.z = bbmin.z; omax.z = bbmax.z; } else { omin.z = bbmax.z; omax.z = bbmin.z; }
            if(omax.dist(p) < 0) { mask &= ~(1<<i); goto nextsplit; }
            if(omin.dist(p) < 0) goto notinside;
        }
        mask &= (2<<i)-1;
        break;
    notinside:
        while(++k < 4)
        {
            const plane &p = split.cull[k];
            ivec omax(p.x > 0 ? bbmax.x : bbmin.x, p.y > 0 ? bbmax.y : bbmin.y, p.z > 0 ? bbmax.z : bbmin.z);
            if(omax.dist(p) < 0) { mask &= ~(1<<i); break; }
        }
    nextsplit:;
    }
    return mask;
}

int calcspherecsmsplits(const vec &center, float radius)
{
    int mask = (1<<csmsplits)-1;
    if(!csmcull) return mask;
    loopi(csmsplits)
    {
        const cascadedshadowmap::splitinfo &split = csm.splits[i];
        if(split.idx < 0) { mask &= ~(1<<i); continue; }
        int k;
        for(k = 0; k < 4; k++)
        {
            const plane &p = split.cull[k];
            float dist = p.dist(center);
            if(dist < -radius) { mask &= ~(1<<i); goto nextsplit; }
            if(dist < radius) goto notinside;
        }
        mask &= (2<<i)-1;
        break;
    notinside:
        while(++k < 4)
        {
            const plane &p = split.cull[k];
            if(p.dist(center) < -radius) { mask &= ~(1<<i); break; }
        }
    nextsplit:;
    }
    return mask;
}

struct reflectiveshadowmap
{
    matrix4 model, proj;
    vec lightview;
    plane cull[4];
    vec scale, offset;
    vec center, bounds;
    void setup();
    void getmodelmatrix();
    void getprojmatrix();
    void gencullplanes();
} rsm;

void reflectiveshadowmap::setup()
{
    getmodelmatrix();
    getprojmatrix();
    gencullplanes();
}

void reflectiveshadowmap::getmodelmatrix()
{
    model = viewmatrix;
    model.rotate_around_x(getdirectionallightpitch()*RAD);
    model.rotate_around_z((180 - getdirectionallightyaw())*RAD);
}

void reflectiveshadowmap::getprojmatrix()
{
    lightview = vec(getdirectionallightdir()).neg();

    // find z extent
    float minz = lightview.project_bb(worldmin, worldmax), maxz = lightview.project_bb(worldmax, worldmin),
          zmargin = max((maxz - minz)*rsmdepthmargin, 0.5f*(rsmdepthrange - (maxz - minz)));
    minz -= zmargin;
    maxz += zmargin;

    vec c;
    float radius = calcfrustumboundsphere(rhnearplane, rhfarplane, camera1->o, camdir, c);

    // compute the projected bounding box of the sphere
    vec tc;
    model.transform(c, tc);
    const float pradius = ceil((radius + gidist) * rsmpradiustweak), step = (2*pradius) / rsmsize;
    vec2 tcoff = vec2(tc).sub(pradius).div(step);
    tcoff.x = floor(tcoff.x);
    tcoff.y = floor(tcoff.y);
    center = vec(vec2(tcoff).mul(step).add(pradius), -0.5f*(minz + maxz));
    bounds = vec(pradius, pradius, 0.5f*(maxz - minz));

    scale = vec(1/step, 1/step, -1/(maxz - minz));
    offset = vec(-tcoff.x, -tcoff.y, -minz/(maxz - minz));

    proj.identity();
    proj.settranslation(2*offset.x/rsmsize - 1, 2*offset.y/rsmsize - 1, 2*offset.z - 1);
    proj.setscale(2*scale.x/rsmsize, 2*scale.y/rsmsize, 2*scale.z);
}

void reflectiveshadowmap::gencullplanes()
{
    matrix4 mvp;
    mvp.mul(proj, model);
    vec4 px = mvp.rowx(), py = mvp.rowy(), pw = mvp.roww();
    cull[0] = plane(vec4(pw).add(px)).normalize(); // left plane
    cull[1] = plane(vec4(pw).sub(px)).normalize(); // right plane
    cull[2] = plane(vec4(pw).add(py)).normalize(); // bottom plane
    cull[3] = plane(vec4(pw).sub(py)).normalize(); // top plane
}

int calcbbrsmsplits(const ivec &bbmin, const ivec &bbmax)
{
    if(!rsmcull) return 1;
    loopk(4)
    {
        const plane &p = rsm.cull[k];
        ivec omin, omax;
        if(p.x > 0) { omin.x = bbmin.x; omax.x = bbmax.x; } else { omin.x = bbmax.x; omax.x = bbmin.x; }
        if(p.y > 0) { omin.y = bbmin.y; omax.y = bbmax.y; } else { omin.y = bbmax.y; omax.y = bbmin.y; }
        if(p.z > 0) { omin.z = bbmin.z; omax.z = bbmax.z; } else { omin.z = bbmax.z; omax.z = bbmin.z; }
        if(omax.dist(p) < 0) return 0;
        if(omin.dist(p) < 0) while(++k < 4)
        {
            const plane &p = rsm.cull[k];
            ivec omax(p.x > 0 ? bbmax.x : bbmin.x, p.y > 0 ? bbmax.y : bbmin.y, p.z > 0 ? bbmax.z : bbmin.z);
            if(omax.dist(p) < 0) return 0;
        }
    }
    return 1;
}

int calcspherersmsplits(const vec &center, float radius)
{
    if(!rsmcull) return 1;
    loopk(4)
    {
        const plane &p = rsm.cull[k];
        float dist = p.dist(center);
        if(dist < -radius) return 0;
        if(dist < radius) while(++k < 4)
        {
            const plane &p = rsm.cull[k];
            if(p.dist(center) < -radius) return 0;
        }
    }
    return 1;
}

struct radiancehints
{
    struct splitinfo
    {
        float nearplane, farplane;
        vec offset, scale;
        vec center; float bounds;
        vec cached; bool copied;

        splitinfo() : center(-1e16f, -1e16f, -1e16f), bounds(-1e16f), cached(-1e16f, -1e16f, -1e16f), copied(false) {}

        void clearcache() { bounds = -1e16f; }
    } splits[RH_MAXSPLITS];

    vec dynmin, dynmax, prevdynmin, prevdynmax;

    radiancehints()
        : dynmin(1e16f, 1e16f, 1e16f), dynmax(-1e16f, -1e16f, -1e16f), prevdynmin(1e16f, 1e16f, 1e16f), prevdynmax(-1e16f, -1e16f, -1e16f) {}

    void setup();
    void updatesplitdist();
    void bindparams();
    void renderslices();

    void clearcache() { loopi(RH_MAXSPLITS) splits[i].clearcache(); }
    bool allcached() const { loopi(rhsplits) if(splits[i].cached != splits[i].center) return false; return true; }
} rh;

void binddeferredshadowparams()
{
    csm.bindparams();
    rh.bindparams();
}

void clearradiancehintscache()
{
    rh.clearcache();
    memset(rhclearmasks, 0, sizeof(rhclearmasks));
}

void radiancehints::updatesplitdist()
{
    float lambda = rhsplitweight, nd = rhnearplane, fd = rhfarplane, ratio = fd/nd;
    splits[0].nearplane = nd;
    for(int i = 1; i < rhsplits; ++i)
    {
        float si = i / float(rhsplits);
        splits[i].nearplane = lambda*(nd*pow(ratio, si)) + (1-lambda)*(nd + (fd - nd)*si);
        splits[i-1].farplane = splits[i].nearplane * 1.005f;
    }
    splits[rhsplits-1].farplane = fd;
}

void radiancehints::setup()
{
    updatesplitdist();

    loopi(rhsplits)
    {
        splitinfo &split = splits[i];

        vec c;
        float radius = calcfrustumboundsphere(split.nearplane, split.farplane, camera1->o, camdir, c);

        // compute the projected bounding box of the sphere
        const float pradius = ceil(radius * rhpradiustweak), step = (2*pradius) / rhgrid;
        vec offset = vec(c).sub(pradius).div(step);
        offset.x = floor(offset.x);
        offset.y = floor(offset.y);
        offset.z = floor(offset.z);
        split.cached = split.bounds == pradius ? split.center : vec(-1e16f, -1e16f, -1e16f);
        split.center = vec(offset).mul(step).add(pradius);
        split.bounds = pradius;

        // modify mvp with a scale and offset
        // now compute the update model view matrix for this split
        split.scale = vec(1/(step*(rhgrid+2*rhborder)), 1/(step*(rhgrid+2*rhborder)), 1/(step*(rhgrid+2*rhborder)*rhsplits));
        split.offset = vec(-(offset.x-rhborder)/(rhgrid+2*rhborder), -(offset.y-rhborder)/(rhgrid+2*rhborder),
                           (i - (offset.z-rhborder)/(rhgrid+2*rhborder))/float(rhsplits));
    }
}

void radiancehints::bindparams()
{
    float step = 2*splits[0].bounds/rhgrid;
    GLOBALPARAMF(rhnudge, rhnudge*step);

    static GlobalShaderParam rhtc("rhtc");
    vec4 *rhtcv = rhtc.reserve<vec4>(rhsplits);
    loopi(rhsplits)
    {
        splitinfo &split = splits[i];
        rhtcv[i] = vec4(vec(split.center).mul(-split.scale.x), split.scale.x);//split.bounds*(1 + rhborder*2*0.5f/rhgrid));
    }
    GLOBALPARAMF(rhbounds, 0.5f*(rhgrid + rhborder)/float(rhgrid + 2*rhborder));
}

bool useradiancehints()
{
    return (!renderer::lighting::physical() || !renderer::lighting::probes::active() ||
            renderer::lighting::baking::lightmapworldprobefallback()) &&
           !getdirectionallightcolor().iszero() && csmshadowmap && gi && giscale && gidist;
}

int getradiancehinttextures(unsigned int *textures)
{
    if(!useradiancehints() || !rhfbo) return 0;
    loopi(4) textures[i] = rhtex[i];
    rh.bindparams();
    return rhsplits;
}

void bindvolumetriclighting(int shadowunit, int rhunit, int skyunit, int &csmcount, int &rhcount)
{
    csmcount = csm.rendered ? csmsplits : 0;
    rhcount = useradiancehints() && rhfbo ? rhsplits : 0;

    glActiveTexture_(GL_TEXTURE0 + shadowunit);
    glBindTexture(shadowatlastarget, shadowatlastex);
    setsmcomparemode();
    if(csmcount) csm.bindparams();

    loopi(4)
    {
        glActiveTexture_(GL_TEXTURE0 + rhunit + i);
        glBindTexture(GL_TEXTURE_3D, rhcount ? rhtex[i] : 0);
    }
    if(rhcount) rh.bindparams();

    renderer::skylight::bindvolumetric(skyunit);
    GLOBALPARAMF(shadowatlasscale, 1.0f/shadowatlaspacker.w, 1.0f/shadowatlaspacker.h);
    glActiveTexture_(GL_TEXTURE0);
}

void rebuildshadowcache()
{
    shadowcache.reset();
    if(smcache)
    {
        int evictx = ((evictshadowcache%SHADOWCACHE_EVICT)*shadowatlaspacker.w)/SHADOWCACHE_EVICT,
            evicty = ((evictshadowcache/SHADOWCACHE_EVICT)*shadowatlaspacker.h)/SHADOWCACHE_EVICT,
            evictx2 = (((evictshadowcache%SHADOWCACHE_EVICT)+1)*shadowatlaspacker.w)/SHADOWCACHE_EVICT,
            evicty2 = (((evictshadowcache/SHADOWCACHE_EVICT)+1)*shadowatlaspacker.h)/SHADOWCACHE_EVICT;
        loopv(shadowmaps)
        {
            shadowmapinfo &sm = shadowmaps[i];
            if(sm.light < 0 || !sm.cacheable) continue;
            lightinfo &l = lights[sm.light];
            if(sm.cached && shadowcachefull)
            {
                int w = l.spot ? sm.size : sm.size*3, h = l.spot ? sm.size : sm.size*2;
                if(sm.x < evictx2 && sm.x + w > evictx && sm.y < evicty2 && sm.y + h > evicty) continue;
            }
            shadowcache[l] = sm;
        }
        if(shadowcachefull)
        {
            evictshadowcache = (evictshadowcache + 1)%(SHADOWCACHE_EVICT*SHADOWCACHE_EVICT);
            shadowcachefull = false;
        }
    }
}

void resetshadowatlas()
{
    shadowmaps.setsize(0);
    localvsmupdates.setsize(0);
    shadowatlaspacker.reset();
}

uint bindreflectioncsm(int shadowunit, int &cascades)
{
    cascades = csm.rendered && shadowatlastex ? csmsplits : 0;
    uint mask = 0;
    loopi(cascades) if(csm.splits[i].idx >= 0) mask |= 1u << i;
    if(!mask) return 0;

    // Keep comparison filtering independent of the deferred atlas sampling mode.
    if(!reflectionshadowsampler)
    {
        glGenSamplers_(1, &reflectionshadowsampler);
        if(!reflectionshadowsampler) return 0;
        glSamplerParameteri_(reflectionshadowsampler, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glSamplerParameteri_(reflectionshadowsampler, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glSamplerParameteri_(reflectionshadowsampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glSamplerParameteri_(reflectionshadowsampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glSamplerParameteri_(reflectionshadowsampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glSamplerParameteri_(reflectionshadowsampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glActiveTexture_(GL_TEXTURE0 + shadowunit);
    glBindTexture(shadowatlastarget, shadowatlastex);
    glBindSampler_(shadowunit, reflectionshadowsampler);
    csm.bindparams();
    GLOBALPARAMF(shadowatlasscale, 1.0f/shadowatlaspacker.w, 1.0f/shadowatlaspacker.h);
    return mask;
}

void renderer::particles::bindlightingresources(int &cascades, int &hints, int &filter, bool &rectangle, int *atlasstate)
{
    rectangle = shadowatlastarget == GL_TEXTURE_RECTANGLE;
    filter = smfilter;
    glActiveTexture_(rectangle ? GL_TEXTURE5 : GL_TEXTURE4);
    glBindTexture(shadowatlastarget, shadowatlastex);
    glGetTexParameteriv(shadowatlastarget, GL_TEXTURE_COMPARE_MODE, atlasstate);
    glGetTexParameteriv(shadowatlastarget, GL_TEXTURE_MIN_FILTER, atlasstate + 1);
    glGetTexParameteriv(shadowatlastarget, GL_TEXTURE_MAG_FILTER, atlasstate + 2);
    bindvolumetriclighting(rectangle ? 5 : 4, 6, 12, cascades, hints);
    // Forward particles can still see the directional light when the opaque CSM is disabled.
    setdirectionallightglobals();
    setambientlightglobals();
    renderer::skylight::binddeferred(cascades > 0 || hints > 0);
}

void renderer::particles::restorelightingresources(const int *atlasstate)
{
    // The atlas is still bound on its forward unit here.
    glActiveTexture_(shadowatlastarget == GL_TEXTURE_RECTANGLE ? GL_TEXTURE5 : GL_TEXTURE4);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_COMPARE_MODE, atlasstate[0]);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_MIN_FILTER, atlasstate[1]);
    glTexParameteri(shadowatlastarget, GL_TEXTURE_MAG_FILTER, atlasstate[2]);
}

void reservecachedlightshadows(bool deferlocals)
{
    smused = 0;

    if(smcache && !smnoshadow && shadowcache.numelems) loop(mismatched, 2) loopv(lightorder)
    {
        int idx = lightorder[i];
        lightinfo &l = lights[idx];
        if(l.noshadow() || (deferlocals && deferlocalshadows(l))) continue;

        shadowcacheval *cached = shadowcache.access(l);
        if(!cached) continue;

        float prec = smprec, lod;
        int w, h;
        if(l.spot) { w = 1; h = 1; prec *= tan360(l.spot); lod = smspotprec; }
        else { w = 3; h = 2; lod = smcubeprec; }
        lod *= clamp(l.radius * prec / sqrtf(max(1.0f, l.dist/l.radius)), float(smminsize), float(smmaxsize));
        int size = (clamp(int(ceil((lod * shadowatlaspacker.w) / SHADOWATLAS_SIZE)), 1, shadowatlaspacker.w / w) + smalign)&~smalign;
        w *= size;
        h *= size;

        if(mismatched)
        {
            if(cached->size == size) continue;

            ushort x = USHRT_MAX, y = USHRT_MAX;
            if(!shadowatlaspacker.insert(x, y, w, h)) continue;
            addshadowmap(x, y, size, l.shadowmap, idx);
        }
        else
        {
            if(cached->size != size) continue;

            ushort x = cached->x, y = cached->y;
            shadowatlaspacker.reserve(x, y, w, h);
            addshadowmap(x, y, size, l.shadowmap, idx, cached);
        }

        smused += w*h;
    }
}

void allocatelightshadow(lightinfo &l, int idx)
{
    float prec = smprec, lod;
    int w, h;
    if(l.spot) { w = 1; h = 1; prec *= tan360(l.spot); lod = smspotprec; }
    else { w = 3; h = 2; lod = smcubeprec; }
    lod *= clamp(l.radius * prec / sqrtf(max(1.0f, l.dist/l.radius)), float(smminsize), float(smmaxsize));
    int size = (clamp(int(ceil((lod * shadowatlaspacker.w) / SHADOWATLAS_SIZE)), 1, shadowatlaspacker.w / w) + smalign)&~smalign;
    w *= size;
    h *= size;
    ushort x = USHRT_MAX, y = USHRT_MAX;
    if(shadowatlaspacker.insert(x, y, w, h))
    {
        addshadowmap(x, y, size, l.shadowmap, idx);
        smused += w*h;
    }
    else if(smcache) shadowcachefull = true;
}

static bool inoq = false;
static bool csmdeferred = false;
VAR(csminoq, 0, 1, 1);
VAR(sminoq, 0, 1, 1);
VAR(rhinoq, 0, 1, 1);

static inline bool shouldworkinoq()
{
    return !drawtex && oqfrags && (!wireframe || !editmode);
}

static inline void nogiquad(int x, int y, int w, int h)
{
    gle::attribf(x, y+h);
    gle::attribf(x+w, y+h);
    gle::attribf(x+w, y);
    gle::attribf(x, y);
}

static inline bool rendernogi(cube *c, const ivec &o, int size, const ivec &bbmin, const ivec &bbmax, int minsize)
{
    ivec mid = ivec(o).add(size);
    uchar overlap = 0;
    if(bbmin.y < mid.y)
    {
        if(bbmin.x < mid.x)
        {
            if((bbmin.z < mid.z && (c[0].children ? rendernogi(c[0].children, ivec(o.x, o.y, o.z), size>>1, bbmin, bbmax, minsize) :
                                    c[0].material&MAT_NOGI)) ||
               (bbmax.z > mid.z && (c[4].children ? rendernogi(c[4].children, ivec(o.x, o.y, mid.z), size>>1, bbmin, bbmax, minsize) :
                                    c[4].material&MAT_NOGI)))
                overlap |= 1;
        }
        if(bbmax.x > mid.x)
        {
            if((bbmin.z < mid.z && (c[1].children ? rendernogi(c[1].children, ivec(mid.x, o.y, o.z), size>>1, bbmin, bbmax, minsize) :
                                    c[1].material&MAT_NOGI)) ||
               (bbmax.z > mid.z && (c[5].children ? rendernogi(c[5].children, ivec(mid.x, o.y, mid.z), size>>1, bbmin, bbmax, minsize) :
                                    c[5].material&MAT_NOGI)))
                overlap |= 2;
        }
    }
    if(bbmax.y > mid.y)
    {
        if(bbmin.x < mid.x)
        {
            if((bbmin.z < mid.z && (c[2].children ? rendernogi(c[2].children, ivec(o.x, mid.y, o.z), size>>1, bbmin, bbmax, minsize) :
                                    c[2].material&MAT_NOGI)) ||
               (bbmax.z > mid.z && (c[6].children ? rendernogi(c[6].children, ivec(o.x, mid.y, mid.z), size>>1, bbmin, bbmax, minsize) :
                                    c[6].material&MAT_NOGI)))
                overlap |= 4;
        }
        if(bbmax.x > mid.x)
        {
            if((bbmin.z < mid.z && (c[3].children ? rendernogi(c[3].children, ivec(mid.x, mid.y, o.z), size>>1, bbmin, bbmax, minsize) :
                                    c[3].material&MAT_NOGI)) ||
               (bbmax.z > mid.z && (c[7].children ? rendernogi(c[7].children, ivec(mid.x, mid.y, mid.z), size>>1, bbmin, bbmax, minsize) :
                                    c[7].material&MAT_NOGI)))
                overlap |= 8;
        }
    }
    if(!overlap) return false;
    if(overlap == 0xF || size <= minsize) return true;
    if(overlap&1)
    {
        if(overlap&2) nogiquad(o.x, o.y, 2*size, size);
        else nogiquad(o.x, o.y, size, size);
    }
    else if(overlap&2) nogiquad(o.x+size, o.y, size, size);
    if(overlap&4)
    {
        if(overlap&8) nogiquad(o.x, o.y+size, 2*size, size);
        else nogiquad(o.x, o.y+size, size, size);
    }
    else if(overlap&8) nogiquad(o.x+size, o.y+size, size, size);
    return false;
}

static inline void rendernogi(const ivec &bbmin, const ivec &bbmax, int minsize)
{
    if(rendernogi(worldroot, ivec(0, 0, 0), worldsize>>1, ivec(bbmin).max(nogimin), ivec(bbmax).min(nogimax), minsize))
        nogiquad(0, 0, worldsize, worldsize);
}

static inline void rhquad(float x1, float y1, float x2, float y2, float tx1, float ty1, float tx2, float ty2, float tz)
{
    gle::begin(GL_TRIANGLE_STRIP);
    gle::attribf(x2, y1); gle::attribf(tx2, ty1, tz);
    gle::attribf(x1, y1); gle::attribf(tx1, ty1, tz);
    gle::attribf(x2, y2); gle::attribf(tx2, ty2, tz);
    gle::attribf(x1, y2); gle::attribf(tx1, ty2, tz);
    gle::end();
}

static inline void rhquad(float dx1, float dy1, float dx2, float dy2, float dtx1, float dty1, float dtx2, float dty2, float dtz,
                          float px1, float py1, float px2, float py2, float ptx1, float pty1, float ptx2, float pty2, float ptz)
{
    gle::begin(GL_TRIANGLE_STRIP);
    gle::attribf(dx2, dy1); gle::attribf(dtx2, dty1, dtz);
        gle::attribf(px2, py1); gle::attribf(ptx2, pty1, ptz);
    gle::attribf(dx1, dy1); gle::attribf(dtx1, dty1, dtz);
        gle::attribf(px1, py1); gle::attribf(ptx1, pty1, ptz);
    gle::attribf(dx1, dy2); gle::attribf(dtx1, dty2, dtz);
        gle::attribf(px1, py2); gle::attribf(ptx1, pty2, ptz);
    gle::attribf(dx2, dy2); gle::attribf(dtx2, dty2, dtz);
        gle::attribf(px2, py2); gle::attribf(ptx2, pty2, ptz);
    gle::attribf(dx2, dy1); gle::attribf(dtx2, dty1, dtz);
        gle::attribf(px2, py1); gle::attribf(ptx2, pty1, ptz);
    gle::end();
}

void radiancehints::renderslices()
{
    int sw = rhgrid+2*rhborder, sh = rhgrid+2*rhborder;
    glBindFramebuffer_(GL_FRAMEBUFFER, rhfbo);
    if(!rhrect)
    {
        glViewport(0, 0, sw, sh);
        if(rhcache)
        {
            loopi(4) swap(rhtex[i], rhtex[i+4]);
            uint clearmasks[RH_MAXSPLITS][(RH_MAXGRID+2+31)/32];
            memcpy(clearmasks, rhclearmasks[0], sizeof(clearmasks));
            memcpy(rhclearmasks[0], rhclearmasks[1], sizeof(clearmasks));
            memcpy(rhclearmasks[1], clearmasks, sizeof(clearmasks));
        }
    }

    GLOBALPARAMF(rhatten, 1.0f/(gidist*gidist));
    GLOBALPARAMF(rsmspread, gidist*rsmspread*rsm.scale.x, gidist*rsmspread*rsm.scale.y);
    GLOBALPARAMF(rhaothreshold, splits[0].bounds/rhgrid);
    GLOBALPARAMF(rhaoatten, 1.0f/(gidist*rsmspread));
    GLOBALPARAMF(rhaoheight, gidist*rsmspread);

    matrix4 rsmtcmatrix;
    rsmtcmatrix.identity();
    rsmtcmatrix.settranslation(rsm.offset);
    rsmtcmatrix.setscale(rsm.scale);
    rsmtcmatrix.mul(rsm.model);
    GLOBALPARAM(rsmtcmatrix, rsmtcmatrix);

    matrix4 rsmworldmatrix;
    rsmworldmatrix.invert(rsmtcmatrix);
    GLOBALPARAM(rsmworldmatrix, rsmworldmatrix);

    glBindTexture(GL_TEXTURE_RECTANGLE, rsmdepthtex);
    glActiveTexture_(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_RECTANGLE, rsmcolortex);
    glActiveTexture_(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_RECTANGLE, rsmnormaltex);
    if(rhborder) loopi(4)
    {
        glActiveTexture_(GL_TEXTURE3 + i);
        glBindTexture(GL_TEXTURE_3D, rhtex[i]);
    }
    if(rhcache) loopi(4)
    {
        glActiveTexture_(GL_TEXTURE7 + i);
        glBindTexture(GL_TEXTURE_3D, rhtex[rhrect ? i : 4+i]);
    }
    glActiveTexture_(GL_TEXTURE0);

    glClearColor(0.5f, 0.5f, 0.5f, 0);
    if(rhrect) glEnable(GL_SCISSOR_TEST);

    gle::defvertex(2);
    gle::deftexcoord0(3);

    bool prevcached = true;
    int cx = -1, cy = -1;
    loopirev(rhsplits)
    {
        splitinfo &split = splits[i];
        float cellradius = split.bounds/rhgrid, step = 2*cellradius, nudge = rhnudge*2*splits[0].bounds/rhgrid + rhworldbias*step;
        vec cmin, cmax, dmin(1e16f, 1e16f, 1e16f), dmax(-1e16f, -1e16f, -1e16f), bmin(1e16f, 1e16f, 1e16f), bmax(-1e16f, -1e16f, -1e16f);
        loopk(3)
        {
            cmin[k] = floor((worldmin[k] - nudge - (split.center[k] - split.bounds))/step)*step + split.center[k] - split.bounds;
            cmax[k] = ceil((worldmax[k] + nudge - (split.center[k] - split.bounds))/step)*step + split.center[k] - split.bounds;
        }
        if(prevdynmin.z < prevdynmax.z) loopk(3)
        {
            dmin[k] = min(dmin[k], (float)floor((prevdynmin[k] - gidist - cellradius - (split.center[k] - split.bounds))/step)*step +
                                   split.center[k] - split.bounds);
            dmax[k] = max(dmax[k], (float)ceil((prevdynmax[k] + gidist + cellradius - (split.center[k] - split.bounds))/step)*step +
                                   split.center[k] - split.bounds);
        }
        if(dynmin.z < dynmax.z) loopk(3)
        {
            dmin[k] = min(dmin[k], (float)floor((dynmin[k] - gidist - cellradius - (split.center[k] - split.bounds))/step)*step +
                                   split.center[k] - split.bounds);
            dmax[k] = max(dmax[k], (float)ceil((dynmax[k] + gidist + cellradius - (split.center[k] - split.bounds))/step)*step +
                                   split.center[k] - split.bounds);
        }

        if((rhrect || !rhcache || hasCI) && split.cached == split.center && (!rhborder || prevcached) && !rhforce &&
           (dmin.x > split.center.x + split.bounds || dmax.x < split.center.x - split.bounds ||
            dmin.y > split.center.y + split.bounds || dmax.y < split.center.y - split.bounds ||
            dmin.z > split.center.z + split.bounds || dmax.z < split.center.z - split.bounds))
        {
            if(rhrect || !rhcache || split.copied) continue;
            split.copied = true;
            loopk(4) glCopyImageSubData_(rhtex[4+k], GL_TEXTURE_3D, 0, 0, 0, i*sh, rhtex[k], GL_TEXTURE_3D, 0, 0, 0, i*sh, sw, sh, sh);
            continue;
        }

        prevcached = false;
        split.copied = false;

        GLOBALPARAM(rhcenter, split.center);
        GLOBALPARAMF(rhbounds, split.bounds);
        GLOBALPARAMF(rhspread, cellradius);

        if(rhborder && i + 1 < rhsplits)
        {
            GLOBALPARAMF(bordercenter, 0.5f, 0.5f, float(i+1 + 0.5f)/rhsplits);
            GLOBALPARAMF(borderrange, 0.5f - 0.5f/(rhgrid+2), 0.5f - 0.5f/(rhgrid+2), (0.5f - 0.5f/(rhgrid+2))/rhsplits);
            GLOBALPARAMF(borderscale, rhgrid+2, rhgrid+2, (rhgrid+2)*rhsplits);

            splitinfo &next = splits[i+1];
            loopk(3)
            {
                bmin[k] = floor((max(float(worldmin[k] - nudge), next.center[k] - next.bounds) -
                                (split.center[k] - split.bounds))/step)*step + split.center[k] - split.bounds;
                bmax[k] = ceil((min(float(worldmax[k] + nudge), next.center[k] + next.bounds) -
                               (split.center[k] - split.bounds))/step)*step + split.center[k] - split.bounds;
            }
        }

        uint clearmasks[(RH_MAXGRID+2+31)/32];
        memset(clearmasks, 0xFF, sizeof(clearmasks));

        int sy = rhrect ? i*sh : 0;
        loopjrev(sh)
        {
            int sx = rhrect ? j*sw : 0;

            #define BIND_SLICE do { \
                if(rhrect) \
                { \
                    glViewport(sx, sy, sw, sh); \
                    glScissor(sx, sy, sw, sh); \
                } \
                else \
                { \
                    glFramebufferTexture3D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_3D, rhtex[0], 0, i*sh + j); \
                    glFramebufferTexture3D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_3D, rhtex[1], 0, i*sh + j); \
                    glFramebufferTexture3D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_3D, rhtex[2], 0, i*sh + j); \
                    glFramebufferTexture3D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT3, GL_TEXTURE_3D, rhtex[3], 0, i*sh + j); \
                } \
            } while(0)

            float x1 = split.center.x - split.bounds, x2 = split.center.x + split.bounds,
                  y1 = split.center.y - split.bounds, y2 = split.center.y + split.bounds,
                  z = split.center.z - split.bounds + (j-rhborder+0.5f)*step,
                  vx1 = -1 + rhborder*2.0f/(rhgrid+2), vx2 = 1 - rhborder*2.0f/(rhgrid+2),
                  vy1 = -1 + rhborder*2.0f/(rhgrid+2), vy2 = 1 - rhborder*2.0f/(rhgrid+2),
                  tx1 = x1, tx2 = x2, ty1 = y1, ty2 = y2;
            bool clipped = false;

            if(rhborder && i + 1 < rhsplits)
            {
                splitinfo &next = splits[i+1];
                float bx1 = x1-step, bx2 = x2+step, by1 = y1-step, by2 = y2+step, bz = z,
                      bvx1 = -1, bvx2 = 1, bvy1 = -1, bvy2 = 1,
                      btx1 = bx1, btx2 = bx2, bty1 = by1, bty2 = by2;

                if(rhclipgrid)
                {
                    if(bz < bmin.z || bz > bmax.z) goto noborder;
                    if(bx1 < bmin.x || bx2 > bmax.x || by1 < bmin.y || by2 > bmax.y)
                    {
                        btx1 = max(bx1, bmin.x);
                        btx2 = min(bx2, bmax.x);
                        bty1 = max(by1, bmin.y);
                        bty2 = min(by2, bmax.y);
                        if(btx1 > tx2 || bty1 > bty2) goto noborder;
                        bvx1 += 2*(btx1 - bx1)/(bx2 - bx1);
                        bvx2 += 2*(btx2 - bx2)/(bx2 - bx1);
                        bvy1 += 2*(bty1 - by1)/(by2 - by1);
                        bvy2 += 2*(bty2 - by2)/(by2 - by1);
                        clipped = true;
                    }
                }

                btx1 = btx1*next.scale.x + next.offset.x;
                btx2 = btx2*next.scale.x + next.offset.x;
                bty1 = bty1*next.scale.y + next.offset.y;
                bty2 = bty2*next.scale.y + next.offset.y;
                bz = bz*next.scale.z + next.offset.z;

                BIND_SLICE;
                if(clipped) glClear(GL_COLOR_BUFFER_BIT);

                SETSHADER(radiancehintsborder);
                rhquad(bvx1, bvy1, bvx2, bvy2, btx1, bty1, btx2, bty2, bz);

                clearmasks[j/32] &= ~(1 << (j%32));
            }

        noborder:
            if(j < rhborder || j >= rhgrid + rhborder)
            {
            skipped:
                if(clearmasks[j/32] & (1 << (j%32)) && (!rhrect || cx < 0) && !(rhclearmasks[0][i][j/32] & (1 << (j%32))))
                {
                    BIND_SLICE;
                    glClear(GL_COLOR_BUFFER_BIT);
                    cx = sx;
                    cy = sy;
                }
                continue;
            }

            if(rhclipgrid)
            {
                if(z < cmin.z || z > cmax.z) goto skipped;
                if(x1 < cmin.x || x2 > cmax.x || y1 < cmin.y || y2 > cmax.y)
                {
                    tx1 = max(x1, cmin.x);
                    tx2 = min(x2, cmax.x);
                    ty1 = max(y1, cmin.y);
                    ty2 = min(y2, cmax.y);
                    if(tx1 > tx2 || ty1 > ty2) goto skipped;
                    vx1 += 2*rhgrid/float(sw)*(tx1 - x1)/(x2 - x1);
                    vx2 += 2*rhgrid/float(sw)*(tx2 - x2)/(x2 - x1);
                    vy1 += 2*rhgrid/float(sh)*(ty1 - y1)/(y2 - y1);
                    vy2 += 2*rhgrid/float(sh)*(ty2 - y2)/(y2 - y1);
                    clipped = true;
                }
            }

            if(clearmasks[j/32] & (1 << (j%32)))
            {
                BIND_SLICE;
                if(clipped || (rhborder && i + 1 >= rhsplits)) glClear(GL_COLOR_BUFFER_BIT);
                clearmasks[j/32] &= ~(1 << (j%32));
            }

            if(rhcache && z > split.cached.z - split.bounds && z < split.cached.z + split.bounds)
            {
                float px1 = max(tx1, split.cached.x - split.bounds), px2 = min(tx2, split.cached.x + split.bounds),
                      py1 = max(ty1, split.cached.y - split.bounds), py2 = min(ty2, split.cached.y + split.bounds);
                if(px1 < px2 && py1 < py2)
                {
                    float pvx1 = -1 + rhborder*2.0f/(rhgrid+2) + 2*rhgrid/float(sw)*(px1 - x1)/(x2 - x1),
                          pvx2 = 1 - rhborder*2.0f/(rhgrid+2) + 2*rhgrid/float(sw)*(px2 - x2)/(x2 - x1),
                          pvy1 = -1 + rhborder*2.0f/(rhgrid+2) + 2*rhgrid/float(sh)*(py1 - y1)/(y2 - y1),
                          pvy2 = 1 - rhborder*2.0f/(rhgrid+2) + 2*rhgrid/float(sh)*(py2 - y2)/(y2 - y1),
                          ptx1 = (px1 + split.center.x - split.cached.x)*split.scale.x + split.offset.x,
                          ptx2 = (px2 + split.center.x - split.cached.x)*split.scale.x + split.offset.x,
                          pty1 = (py1 + split.center.y - split.cached.y)*split.scale.y + split.offset.y,
                          pty2 = (py2 + split.center.y - split.cached.y)*split.scale.y + split.offset.y,
                          pz = (z + split.center.z - split.cached.z)*split.scale.z + split.offset.z;

                    if(px1 != tx1 || px2 != tx2 || py1 != ty1 || py2 != ty2)
                    {
                        radiancehintsshader->set();
                        rhquad(pvx1, pvy1, pvx2, pvy2, px1, py1, px2, py2, z,
                                vx1,  vy1,  vx2,  vy2, tx1, ty1, tx2, ty2, z);
                    }

                    if(z > dmin.z && z < dmax.z)
                    {
                        float dx1 = max(px1, dmin.x), dx2 = min(px2, dmax.x),
                              dy1 = max(py1, dmin.y), dy2 = min(py2, dmax.y);
                        if(dx1 < dx2 && dy1 < dy2)
                        {
                            float dvx1 = -1 + rhborder*2.0f/(rhgrid+2) + 2*rhgrid/float(sw)*(dx1 - x1)/(x2 - x1),
                                  dvx2 = 1 - rhborder*2.0f/(rhgrid+2) + 2*rhgrid/float(sw)*(dx2 - x2)/(x2 - x1),
                                  dvy1 = -1 + rhborder*2.0f/(rhgrid+2) + 2*rhgrid/float(sh)*(dy1 - y1)/(y2 - y1),
                                  dvy2 = 1 - rhborder*2.0f/(rhgrid+2) + 2*rhgrid/float(sh)*(dy2 - y2)/(y2 - y1),
                                  dtx1 = (dx1 + split.center.x - split.cached.x)*split.scale.x + split.offset.x,
                                  dtx2 = (dx2 + split.center.x - split.cached.x)*split.scale.x + split.offset.x,
                                  dty1 = (dy1 + split.center.y - split.cached.y)*split.scale.y + split.offset.y,
                                  dty2 = (dy2 + split.center.y - split.cached.y)*split.scale.y + split.offset.y,
                                  dz = (z + split.center.z - split.cached.z)*split.scale.z + split.offset.z;

                            if(dx1 != px1 || dx2 != px2 || dy1 != py1 || dy2 != py2)
                            {
                                SETSHADER(radiancehintscached);
                                rhquad(dvx1, dvy1, dvx2, dvy2, dtx1, dty1, dtx2, dty2, dz,
                                       pvx1, pvy1, pvx2, pvy2, ptx1, pty1, ptx2, pty2, pz);
                            }

                            radiancehintsshader->set();
                            rhquad(dvx1, dvy1, dvx2, dvy2, dx1, dy1, dx2, dy2, z);
                            goto maskslice;
                        }
                    }

                    SETSHADER(radiancehintscached);
                    rhquad(pvx1, pvy1, pvx2, pvy2, ptx1, pty1, ptx2, pty2, pz);
                    goto maskslice;
                }
            }

            radiancehintsshader->set();
            rhquad(vx1, vy1, vx2, vy2, tx1, ty1, tx2, ty2, z);

        maskslice:
            if(i) continue;
            rendernogi(ivec::floor(vec(x1, y1, z - 0.5f*step)), ivec::ceil(vec(x2, y2, z + 0.5f*step)), int(step));
            if(gle::attribbuf.empty()) continue;
            SETSHADER(radiancehintsdisable);
            if(rhborder)
            {
                glScissor(sx + rhborder, sy + rhborder, sw - 2*rhborder, sh - 2*rhborder);
                if(!rhrect) glEnable(GL_SCISSOR_TEST);
            }
            gle::defvertex(2);
            gle::begin(GL_QUADS);
            gle::end();
            if(rhborder && !rhrect) glDisable(GL_SCISSOR_TEST);
            gle::defvertex(2);
            gle::deftexcoord0(3);
        }
        if(rhrect) loopk(4)
        {
            glReadBuffer(GL_COLOR_ATTACHMENT0+k);
            glBindTexture(GL_TEXTURE_3D, rhtex[k]);
            loopj(sh)
            {
                if(clearmasks[j/32] & (1 << (j%32)))
                {
                    if(!(rhclearmasks[0][i][j/32] & (1 << (j%32)))) glCopyTexSubImage3D_(GL_TEXTURE_3D, 0, 0, 0, sy+j, cx, cy, sw, sh);
                    continue;
                }
                glCopyTexSubImage3D_(GL_TEXTURE_3D, 0, 0, 0, sy+j, j*sw, sy, sw, sh);
            }
        }
        memcpy(rhclearmasks[0][i], clearmasks, sizeof(clearmasks));
    }

    if(rhrect) glDisable(GL_SCISSOR_TEST);
}

void renderradiancehints()
{
    lightdebug::scope lighttimer(lightdebug::RADIANCE);
    if(rhinoq && !inoq && shouldworkinoq()) return;
    if(!useradiancehints()) return;

    timer *rhcputimer = begintimer("radiance hints", false);
    renderer::profiling::Timer rhtimer("radiance hints", renderer::profiling::RADIANCE_HINTS);

    rh.setup();
    rsm.setup();

    shadowmapping = SM_REFLECT;
    shadowside = 0;
    shadoworigin = vec(0, 0, 0);
    shadowdir = rsm.lightview;
    shadowbias = rsm.lightview.project_bb(worldmin, worldmax);
    shadowradius = fabs(rsm.lightview.project_bb(worldmax, worldmin));

    findshadowvas();
    findshadowmms();

    shadowmaskbatchedmodels(false);
    batchshadowmapmodels();

    rh.prevdynmin = rh.dynmin;
    rh.prevdynmax = rh.dynmax;
    rh.dynmin = vec(1e16f, 1e16f, 1e16f);
    rh.dynmax = vec(-1e16f, -1e16f, -1e16f);
    if(rhdyntex) dynamicshadowvabounds(1<<shadowside, rh.dynmin, rh.dynmax);
    if(rhdynmm) batcheddynamicmodelbounds(1<<shadowside, rh.dynmin, rh.dynmax);

    if(rhforce || rh.prevdynmin.z < rh.prevdynmax.z || rh.dynmin.z < rh.dynmax.z || !rh.allcached())
    {
        if(inoq)
        {
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDepthMask(GL_TRUE);
        }

        glBindFramebuffer_(GL_FRAMEBUFFER, rsmfbo);

        shadowmatrix.mul(rsm.proj, rsm.model);
        GLOBALPARAM(rsmmatrix, shadowmatrix);
        GLOBALPARAMF(rsmdir, -rsm.lightview.x, -rsm.lightview.y, -rsm.lightview.z);

        glViewport(0, 0, rsmsize, rsmsize);
        glClearColor(0, 0, 0, 0);
        glClear(GL_DEPTH_BUFFER_BIT|GL_COLOR_BUFFER_BIT);

        renderrsmgeom(rhdyntex!=0);
        rendershadowmodelbatches(rhdynmm!=0);

        rh.renderslices();

        if(inoq)
        {
            glBindFramebuffer_(GL_FRAMEBUFFER, msaasamples ? msfbo : gfbo);
            glViewport(0, 0, vieww, viewh);

            glFlush();
        }
    }

    clearbatchedmapmodels();

    shadowmapping = 0;

    rhtimer.end();
    endtimer(rhcputimer);
}

void setupshadowtransparent()
{
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(1, 1, 1, 1);

    glDepthMask(GL_FALSE);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ZERO, GL_SRC_COLOR);
}

void cleanupshadowtransparent()
{
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);

    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
}

static inline bool clearshadowtransparent(int idx, int side)
{
    if(shadowtransparent&(1<<side)) return false;
    shadowcolorclears.add(idx * 6 + side);
    return true;
}

void rendershadowtransparent(int idx, int side, bool cullside = false)
{
    const shadowmapinfo &sm = shadowmaps[idx];
    int sidex = 0, sidey = 0;
    if(sm.light >= 0 && side > 0)
    {
        sidex = (side>>1)*sm.size;
        sidey = (side&1)*sm.size;
    }
    glViewport(sm.x + sidex, sm.y + sidey, sm.size, sm.size);
    glScissor(sm.x + sidex, sm.y + sidey, sm.size, sm.size);
    glClear(GL_COLOR_BUFFER_BIT);

    shadowside = side;

    renderalphashadow(cullside);
    if(shadowmaterial & (1 << side)) rendermaterialshadows();

    if(smfilter) shadowcolorblurs.add(idx * 6 + side);
}

static void bindshadowdepth(bool &atlasbound)
{
    if(atlasbound) return;
    glBindFramebuffer_(GL_FRAMEBUFFER, shadowatlasfbo);
    if(!inoq) glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    atlasbound = true;
}

static void rendercsmshadowmaps(SunShadowDemand demand, bool &atlasbound)
{
    lightdebug::scope lighttimer(lightdebug::SUNSHADOWS);
    if(csminoq && !debugshadowatlas && !inoq && shouldworkinoq() && !csmdeferred) return;

    csm.rendered = 0;

    if(getdirectionallightcolor().iszero() || !csmshadowmap) return;
    if(demand != SunShadowDemand::Required)
    {
        csmdeferred = demand == SunShadowDemand::Deferred;
        return;
    }

    renderer::profiling::Scope csmtimer(renderer::profiling::LEGACY_CSM);
    if(!csm.setup()) return;
    csm.rendered = 1;

    bindshadowdepth(atlasbound);
    if(inoq) glDepthMask(GL_TRUE);

    shadowmapping = SM_CASCADE;
    shadoworigin = vec(0, 0, 0);
    shadowdir = csm.lightview;
    shadowbias = csm.lightview.project_bb(worldmin, worldmax);
    shadowradius = fabs(csm.lightview.project_bb(worldmax, worldmin));

    float polyfactor = csmpolyfactor, polyoffset = csmpolyoffset;
    if(smfilter > 2) { polyfactor = csmpolyfactor2; polyoffset = csmpolyoffset2; }
    if(polyfactor || polyoffset)
    {
        glPolygonOffset(polyfactor, polyoffset);
        glEnable(GL_POLYGON_OFFSET_FILL);
    }

    glEnable(GL_SCISSOR_TEST);

    findshadowvas(smalpha && alphashadow);
    if(shadowtransparent) csm.rendered = 2;
    findshadowmms();

    shadowmaskbatchedmodels(smdynshadow!=0);
    batchshadowmapmodels();

    loopi(csmsplits) if(csm.splits[i].idx >= 0)
    {
        const cascadedshadowmap::splitinfo &split = csm.splits[i];
        const shadowmapinfo &sm = shadowmaps[split.idx];
        if(renderer::hmm::profile) ++renderer::hmm::profile->cascades;

        shadowmatrix.mul(split.proj, csm.model);
        GLOBALPARAM(shadowmatrix, shadowmatrix);

        glViewport(sm.x, sm.y, sm.size, sm.size);
        glScissor(sm.x, sm.y, sm.size, sm.size);
        glClear(GL_DEPTH_BUFFER_BIT);

        shadowside = i;

        // Sauerbraten sunlight traces cube geometry from the receiver without
        // discarding the inward-facing boundary surface. Render static world
        // geometry two-sided so deformed map-edge rock faces still occlude the
        // sun while their sky-textured outer faces remain excluded.
        glDisable(GL_CULL_FACE);
        rendershadowmapworld();
        glEnable(GL_CULL_FACE);
        grass::renderShadow(i);
        rendershadowmodelbatches();
    }

    if(shadowtransparent)
    {
        setupshadowtransparent();
        loopi(csmsplits) if(csm.splits[i].idx >= 0)
        {
            const cascadedshadowmap::splitinfo &split = csm.splits[i];
            if(clearshadowtransparent(split.idx, i)) continue;

            shadowmatrix.mul(split.proj, csm.model);
            GLOBALPARAM(shadowmatrix, shadowmatrix);

            rendershadowtransparent(split.idx, i);
        }
        cleanupshadowtransparent();
    }

    clearbatchedmapmodels();

    glDisable(GL_SCISSOR_TEST);

    if(polyfactor || polyoffset) glDisable(GL_POLYGON_OFFSET_FILL);

    shadowmapping = 0;

    if(inoq)
    {
        glBindFramebuffer_(GL_FRAMEBUFFER, msaasamples ? msfbo : gfbo);
        atlasbound = false;
        glViewport(0, 0, vieww, viewh);

        glFlush();
    }
}

int calcshadowinfo(const extentity &e, vec &origin, float &radius, vec &spotloc, int &spotangle, float &bias)
{
    if(e.attr5&L_NOSHADOW || e.attr1 <= smminradius) return SM_NONE;

    origin = e.o;
    radius = e.attr1;
    int type, w, border;
    float lod;
    if(e.attached && e.attached->type == ET_SPOTLIGHT)
    {
        type = SM_SPOT;
        w = 1;
        border = 0;
        lod = smspotprec;
        spotloc = e.attached->o;
        spotangle = clamp(int(e.attached->attr1), 1, 89);
    }
    else
    {
        type = SM_CUBEMAP;
        w = 3;
        lod = smcubeprec;
        border = smfilter > 2 ? smborder2 : smborder;
        spotloc = e.o;
        spotangle = 0;
    }

    lod *= smminsize;
    int size = (clamp(int(ceil((lod * shadowatlaspacker.w) / SHADOWATLAS_SIZE)), 1, shadowatlaspacker.w / w) + smalign)&~smalign;
    bias = border / float(size - border);

    return type;
}

matrix4 shadowmatrix;

VAR(smcubemodelbatch, 0, 1, 1);

static float localvsmsigma(const lightinfo &l, const shadowmapinfo &sm)
{
    if(localvsmfailed || !hasTF || !hasTRG || glslversion < 130 || l.radius <= 1.0f) return 0;
    const int size = localvsmsize(sm, l.spot != 0);
    if(size < 10 || (!l.spot && sm.size <= (smfilter > 2 ? smborder2 : smborder))) return 0;
    const float extent = localshadowextent(l);
    if(extent <= 0) return 0;
    const float footprint = 0.25f*(size - 2)*extent/l.radius;
    // Approach the blur limit gradually as the emitter grows. The support stays fixed.
    return 0.35f + 2.45f*footprint/(footprint + 2.0f);
}

static void rendershadowmaps(int offset, bool &atlasbound)
{
    lightdebug::scope lighttimer(lightdebug::LOCALSHADOWS);
    if(!(sminoq && !debugshadowatlas && !inoq && shouldworkinoq())) offset = 0;

    for(; offset < shadowmaps.length(); offset++) if(shadowmaps[offset].light >= 0) break;
    if(offset >= shadowmaps.length()) return;

    using namespace renderer::profiling;
    bool pointmaps = false, spotmaps = false;
    if(recordingframe) for(int i = offset; i < shadowmaps.length(); ++i)
    {
        const int light = shadowmaps[i].light;
        if(light < 0) continue;
        if(lights[light].spot) spotmaps = true;
        else pointmaps = true;
        if(spotmaps && pointmaps) break;
    }
    Scope localtimer(spotmaps ? (pointmaps ? LEGACY_LOCAL_SHADOWS : LEGACY_SPOT_SHADOWS) : LEGACY_POINT_SHADOWS, pointmaps || spotmaps);

    bindshadowdepth(atlasbound);
    if(inoq) glDepthMask(GL_TRUE);

    float polyfactor = smpolyfactor, polyoffset = smpolyoffset;
    if(smfilter > 2) { polyfactor = smpolyfactor2; polyoffset = smpolyoffset2; }
    if(polyfactor || polyoffset)
    {
        glPolygonOffset(polyfactor, polyoffset);
        glEnable(GL_POLYGON_OFFSET_FILL);
    }

    glEnable(GL_SCISSOR_TEST);

    const vector<extentity *> &ents = entities::getents();
    for(int i = offset; i < shadowmaps.length(); i++)
    {
        shadowmapinfo &sm = shadowmaps[i];
        if(sm.light < 0) continue;

        lightinfo &l = lights[sm.light];
        extentity *e = l.ent >= 0 ? ents[l.ent] : NULL;

        const float sigma = localvsmsigma(l, sm);
        int border, sidemask;
        if(l.spot)
        {
            shadowmapping = SM_SPOT;
            border = 0;
            sidemask = 1;
        }
        else
        {
            shadowmapping = SM_CUBEMAP;
            border = smfilter > 2 ? smborder2 : smborder;
            sidemask = sigma > 0 ? 0x3F : (drawtex == DRAWTEX_MINIMAP ? 0x2F :
                                          (smsidecull ? cullfrustumsides(l.o, l.radius, sm.size, border) : 0x3F));
        }

        sm.sidemask = sidemask;

        shadoworigin = l.o;
        shadowradius = l.radius;
        shadowbias = border / float(sm.size - border);
        shadowdir = l.dir;
        shadowspot = l.spot;

        findshadowvas(smalpha > 1 && alphashadow > (l.colorshadow() ? 0 : 1));
        shadowmesh *mesh = e ? findshadowmesh(l.ent, *e) : NULL;
        if(shadowtransparent)
        {
            sm.transparent = shadowtransparent;
            marklightbatchalphashadow(l.batched);
        }
        findshadowmms();

        shadowmaskbatchedmodels(!(l.flags&L_NODYNSHADOW) && smdynshadow);
        {
            lightdebug::scope steptimer(lightdebug::SM_BATCH);
            batchshadowmapmodels(mesh != NULL);
        }

        shadowcacheval *cached = NULL;
        int cachemask = 0;
        int requested = sidemask;
        if(smcache)
        {
            int dynmask = smcache <= 1 ? batcheddynamicmodels() | dynamicshadowvas() : 0;
            sm.hmmstate = renderer::hmm::captureshadowstate();
            cached = sm.cached;
            if(cached && cached->hmmstate.displaced == sm.hmmstate.displaced)
            {
                int hmmchanges = 0;
                if(!debugshadowatlas && renderer::hmm::conforming() && !(cached->hmmstate == sm.hmmstate))
                {
                    int reusable = cached->sidemask & ~dynmask;
                    for(vtxarray *va = shadowva; va && (reusable & ~hmmchanges); va = va->rnext)
                        if(va->shadowmask & reusable & ~hmmchanges)
                            hmmchanges |= va->shadowmask & renderer::hmm::shadowchanges(va, cached->hmmstate, sm.hmmstate);
                }
                if(!debugshadowatlas) cachemask = cached->sidemask & ~(dynmask | hmmchanges);
                sm.sidemask |= cachemask;
            }
            sm.sidemask &= ~dynmask;

            sidemask &= ~cachemask;
            if(renderer::hmm::profile) loop(side, 6) if(requested & (1<<side))
            {
                if(cachemask & (1<<side)) ++renderer::hmm::profile->cachehits;
                else ++renderer::hmm::profile->cachemisses;
            }
        }

        sm.vsmsigma = 0;
        if(sigma > 0)
        {
            if(!sidemask && cached && cached->vsmsigma == sigma) sm.vsmsigma = sigma;
            else localvsmupdates.add(localvsmupdate{ i, sigma });
        }
        if(!sidemask)
        {
            lightdebug::scope cleartimer(lightdebug::SM_CLEARBATCH);
            clearbatchedmapmodels();
            continue;
        }

        if(mesh) lightshadowmeshused++;
        loop(side, 6) if(sidemask&(1<<side))
        {
            lightshadowfaces++;
            if(renderer::hmm::profile) ++renderer::hmm::profile->localfaces;
        }
        float smnearclip = SQRT3 / l.radius, smfarclip = SQRT3;
        matrix4 smprojmatrix(vec4(float(sm.size - border) / sm.size, 0, 0, 0),
                              vec4(0, float(sm.size - border) / sm.size, 0, 0),
                              vec4(0, 0, -(smfarclip + smnearclip) / (smfarclip - smnearclip), -1),
                              vec4(0, 0, -2*smnearclip*smfarclip / (smfarclip - smnearclip), 0));

        if(shadowmapping == SM_SPOT)
        {
            glViewport(sm.x, sm.y, sm.size, sm.size);
            glScissor(sm.x, sm.y, sm.size, sm.size);
            glClear(GL_DEPTH_BUFFER_BIT);

            float invradius = 1.0f / l.radius, spotscale = invradius * cotan360(l.spot);
            matrix4 spotmatrix(vec(l.spotx).mul(spotscale), vec(l.spoty).mul(spotscale), vec(l.dir).mul(-invradius));
            spotmatrix.translate(vec(l.o).neg());
            shadowmatrix.mul(smprojmatrix, spotmatrix);
            GLOBALPARAM(shadowmatrix, shadowmatrix);

            glCullFace((l.dir.z >= 0) == !smcullside ? GL_FRONT : GL_BACK);

            shadowside = 0;

            if(mesh)
            {
                lightdebug::scope worldtimer(lightdebug::SM_RENDERMESH);
                rendershadowmesh(mesh);
            }
            else rendershadowmapworld();
            {
                lightdebug::scope steptimer(lightdebug::SM_MODELS);
                rendershadowmodelbatches();
            }

            if(shadowtransparent)
            {
                {
                    lightdebug::scope steptimer(lightdebug::SM_TRANSPARENTSETUP);
                    setupshadowtransparent();
                }
                {
                    lightdebug::scope steptimer(lightdebug::SM_TRANSPARENT);
                    rendershadowtransparent(i, 0, (l.dir.z >= 0) == !smcullside);
                }
                {
                    lightdebug::scope steptimer(lightdebug::SM_TRANSPARENTCLEANUP);
                    cleanupshadowtransparent();
                }
            }
        }
        else
        {
            if(!cachemask)
            {
                int cx1 = sidemask & 0x03 ? 0 : (sidemask & 0xC ? sm.size : 2 * sm.size),
                    cx2 = sidemask & 0x30 ? 3 * sm.size : (sidemask & 0xC ? 2 * sm.size : sm.size),
                    cy1 = sidemask & 0x15 ? 0 : sm.size,
                    cy2 = sidemask & 0x2A ? 2 * sm.size : sm.size;
                glScissor(sm.x + cx1, sm.y + cy1, cx2 - cx1, cy2 - cy1);
                glClear(GL_DEPTH_BUFFER_BIT);
            }
            matrix4 sidematrices[6];
            loop(side, 6) if(sidemask&(1<<side))
            {
                int sidex = (side>>1)*sm.size, sidey = (side&1)*sm.size;
                glViewport(sm.x + sidex, sm.y + sidey, sm.size, sm.size);
                glScissor(sm.x + sidex, sm.y + sidey, sm.size, sm.size);
                if(cachemask) glClear(GL_DEPTH_BUFFER_BIT);

                matrix4 cubematrix(cubeshadowviewmatrix[side]);
                cubematrix.scale(1.0f/l.radius);
                cubematrix.translate(vec(l.o).neg());
                shadowmatrix.mul(smprojmatrix, cubematrix);
                if(smcubemodelbatch) sidematrices[side] = shadowmatrix;
                GLOBALPARAM(shadowmatrix, shadowmatrix);

                glCullFace((side & 1) ^ (side >> 2) ^ smcullside ? GL_FRONT : GL_BACK);

                shadowside = side;

                if(mesh)
                {
                    lightdebug::scope worldtimer(lightdebug::SM_RENDERMESH);
                    rendershadowmesh(mesh);
                }
                else rendershadowmapworld();
                if(!smcubemodelbatch)
                {
                    lightdebug::scope steptimer(lightdebug::SM_MODELS);
                    rendershadowmodelbatches();
                }
            }
            if(smcubemodelbatch)
            {
                lightdebug::scope steptimer(lightdebug::SM_MODELS);
                rendercubeshadowmodelbatches(sidemask, sidematrices, sm.x, sm.y, sm.size, smcullside);
            }
            if(shadowtransparent)
            {
                {
                    lightdebug::scope steptimer(lightdebug::SM_TRANSPARENTSETUP);
                    setupshadowtransparent();
                }
                loop(side, 6) if(sidemask&(1<<side))
                {
                    {
                        lightdebug::scope cleartimer(lightdebug::SM_TRANSPARENTCLEAR);
                        if(clearshadowtransparent(i, side)) continue;
                    }

                    matrix4 cubematrix(cubeshadowviewmatrix[side]);
                    cubematrix.scale(1.0f/l.radius);
                    cubematrix.translate(vec(l.o).neg());
                    shadowmatrix.mul(smprojmatrix, cubematrix);
                    GLOBALPARAM(shadowmatrix, shadowmatrix);

                    {
                        lightdebug::scope steptimer(lightdebug::SM_TRANSPARENT);
                        rendershadowtransparent(i, side, (side & 1) ^ (side >> 2) ^ smcullside);
                    }
                }
                {
                    lightdebug::scope steptimer(lightdebug::SM_TRANSPARENTCLEANUP);
                    cleanupshadowtransparent();
                }
            }
        }

        {
            lightdebug::scope cleartimer(lightdebug::SM_CLEARBATCH);
            clearbatchedmapmodels();
        }
    }

    glCullFace(GL_BACK);
    glDisable(GL_SCISSOR_TEST);

    if(polyfactor || polyoffset) glDisable(GL_POLYGON_OFFSET_FILL);

    shadowmapping = 0;

    if(inoq)
    {
        glBindFramebuffer_(GL_FRAMEBUFFER, msaasamples ? msfbo : gfbo);
        atlasbound = false;
        glViewport(0, 0, vieww, viewh);

        {
            lightdebug::scope steptimer(lightdebug::SM_FLUSH);
            glFlush();
        }
    }
}

static void filtershadowcolors(bool atlasbound)
{
    lightdebug::scope lighttimer(lightdebug::SHADOWFILTER);
    if(shadowfilterfbo)
    {
        glBindFramebuffer_(GL_FRAMEBUFFER, shadowfilterfbo);
        glViewport(0, 0, shadowatlaspacker.w/2, shadowatlaspacker.h/2);
    }
    else
    {
        if(!atlasbound) glBindFramebuffer_(GL_FRAMEBUFFER, shadowatlasfbo);
        glViewport(0, 0, shadowatlaspacker.w, shadowatlaspacker.h);
    }

    glDepthMask(GL_FALSE);

    GLOBALPARAMF(shadowatlasscale, 1.0f/shadowatlaspacker.w, 1.0f/shadowatlaspacker.h);

    if(shadowcolorclears.length())
    {
        SETSHADER(smalphaclear);
        gle::defvertex(2);
        gle::begin(GL_QUADS);
        loopv(shadowcolorclears)
        {
            shadowmapinfo &sm = shadowmaps[shadowcolorclears[i] / 6];
            int side = shadowcolorclears[i] % 6;

            int x = sm.x, y = sm.y;
            if(sm.light >= 0 && side > 0)
            {
                x += (side>>1)*sm.size;
                y += (side&1)*sm.size;
            }

            gle::attribf(x,         y);
            gle::attribf(x,         y+sm.size);
            gle::attribf(x+sm.size, y+sm.size);
            gle::attribf(x+sm.size, y);
        }
        shadowcolorclears.setsize(0);
        xtraverts += gle::end();
    }

    if(shadowcolorblurs.length())
    {
        if(usegatherforsm())
        {
            SETSHADER(smalphablur2d);
            glBindTexture(GL_TEXTURE_2D, shadowcolortex);
        }
        else
        {
            SETSHADER(smalphablurrect);
            glBindTexture(GL_TEXTURE_RECTANGLE, shadowcolortex);
        }
        gle::defvertex(2);
        gle::deftexcoord0(4);
        gle::begin(GL_QUADS);
        loopv(shadowcolorblurs)
        {
            shadowmapinfo &sm = shadowmaps[shadowcolorblurs[i] / 6];
            int side = shadowcolorblurs[i] % 6;

            int x = sm.x, y = sm.y;
            if(sm.light >= 0 && side > 0)
            {
                x += (side>>1)*sm.size;
                y += (side&1)*sm.size;
            }

            gle::attribf(x,         y);         gle::attribf(x, y, x+sm.size, y+sm.size);
            gle::attribf(x,         y+sm.size); gle::attribf(x, y, x+sm.size, y+sm.size);
            gle::attribf(x+sm.size, y+sm.size); gle::attribf(x, y, x+sm.size, y+sm.size);
            gle::attribf(x+sm.size, y);         gle::attribf(x, y, x+sm.size, y+sm.size);
        }
        shadowcolorblurs.setsize(0);
        xtraverts += gle::end();
    }

    glDepthMask(GL_TRUE);
}

static bool setuplocalvsmtarget(GLuint &tex, GLuint &fbo, int w, int h)
{
    if(!tex) glGenTextures(1, &tex);
    createtexture(tex, w, h, NULL, 3, 1, GL_RG32F, GL_TEXTURE_RECTANGLE);
    glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    if(!fbo) glGenFramebuffers_(1, &fbo);
    glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, tex, 0);
    return glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

static bool setuplocalvsm(int scratchsize)
{
    if(!localvsmprepare) localvsmprepare = useshaderbyname(usegatherforsm() ? "localvsmprepare2d" : "localvsmpreparerect");
    if(!localvsmblur) localvsmblur = useshaderbyname("localvsmblur");
    if(!localvsmprepare || !localvsmprepare->loaded() || !localvsmblur || !localvsmblur->loaded()) return false;
    const int width = shadowatlaspacker.w/localvsmdivisor, height = shadowatlaspacker.h/localvsmdivisor;
    if(!localvsmtex && !setuplocalvsmtarget(localvsmtex, localvsmfbo, width, height))
    {
        if(localvsmtex) { glDeleteTextures(1, &localvsmtex); localvsmtex = 0; }
        return false;
    }
    if(scratchsize <= localvsmscratchsize) return true;
    localvsmscratchsize = 0;
    loopi(2) if(!setuplocalvsmtarget(localvsmscratch[i], localvsmscratchfbo[i], scratchsize, scratchsize)) return false;
    localvsmscratchsize = scratchsize;
    return true;
}

static void filterlocalshadowmoments()
{
    if(localvsmupdates.empty()) return;
    lightdebug::scope lighttimer(lightdebug::SHADOWFILTER);

    int maxsize = 0;
    loopv(localvsmupdates)
    {
        const shadowmapinfo &sm = shadowmaps[localvsmupdates[i].map];
        if(sm.light >= 0) maxsize = max(maxsize, localvsmsize(sm, lights[sm.light].spot != 0));
    }
    if(!maxsize)
    {
        localvsmupdates.setsize(0);
        return;
    }

    GLint fbo, viewport[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glActiveTexture_(GL_TEXTURE0);
    if(setuplocalvsm(maxsize + 2*LOCAL_VSM_RADIUS))
    {
        const bool depthtest = glIsEnabled(GL_DEPTH_TEST) != 0, cullface = glIsEnabled(GL_CULL_FACE) != 0;
        const bool blend = glIsEnabled(GL_BLEND) != 0;
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glBindTexture(shadowatlastarget, shadowatlastex);
        setsmnoncomparemode();

        const int border = smfilter > 2 ? smborder2 : smborder;
        static LocalShaderParam kernelparam("vsmkernel"), blurparam("vsmblur"), originparam("vsmblurorigin");
        loopv(localvsmupdates)
        {
            const localvsmupdate &update = localvsmupdates[i];
            shadowmapinfo &sm = shadowmaps[update.map];
            if(sm.light < 0) continue;

            const lightinfo &l = lights[sm.light];
            const int size = localvsmsize(sm, l.spot != 0), scratchsize = size + 2*LOCAL_VSM_RADIUS;
            const int x = sm.x/localvsmdivisor, y = sm.y/localvsmdivisor;
            const float nearplane = SQRT3/l.radius, farplane = SQRT3, depthscale = farplane/(farplane - nearplane);

            glBindFramebuffer_(GL_FRAMEBUFFER, localvsmscratchfbo[0]);
            glViewport(0, 0, scratchsize, scratchsize);
            glBindTexture(shadowatlastarget, shadowatlastex);
            localvsmprepare->set();
            LOCALPARAMF(vsmsource, sm.x + 0.5f*sm.size, sm.y + 0.5f*sm.size, sm.size, l.spot ? 0.0f : 0.5f*(sm.size - border));
            LOCALPARAMF(vsmdecode, depthscale, nearplane*depthscale, 0.5f*scratchsize, 2.0f/(size - 2));
            LOCALPARAMF(vsmatlasscale, 1.0f/shadowatlaspacker.w, 1.0f/shadowatlaspacker.h);
            screenquad();

            // Pair adjacent Gaussian coefficients so one bilinear fetch supplies both taps.
            float weights[LOCAL_VSM_RADIUS + 1], sum = 1.0f;
            weights[0] = 1.0f;
            for(int j = 1; j <= LOCAL_VSM_RADIUS; ++j)
            {
                weights[j] = expf(-0.5f*j*j/(update.sigma*update.sigma));
                sum += 2.0f*weights[j];
            }
            vec2 kernel[LOCAL_VSM_RADIUS/2];
            loopj(LOCAL_VSM_RADIUS/2)
            {
                const int tap = 2*j + 1;
                const float weight = weights[tap] + weights[tap+1];
                kernel[j] = vec2(tap + weights[tap+1]/max(weight, 1e-20f), weight/sum);
            }

            localvsmblur->set();
            kernelparam.setv(kernel, LOCAL_VSM_RADIUS/2);
            blurparam.setf(1, 0, 1.0f/sum);
            originparam.setf(0, 0);
            glBindFramebuffer_(GL_FRAMEBUFFER, localvsmscratchfbo[1]);
            glViewport(LOCAL_VSM_RADIUS, 0, size, scratchsize);
            glBindTexture(GL_TEXTURE_RECTANGLE, localvsmscratch[0]);
            screenquad();

            blurparam.setf(0, 1, 1.0f/sum);
            originparam.setf(LOCAL_VSM_RADIUS - x, LOCAL_VSM_RADIUS - y);
            glBindFramebuffer_(GL_FRAMEBUFFER, localvsmfbo);
            glViewport(x, y, size, size);
            glBindTexture(GL_TEXTURE_RECTANGLE, localvsmscratch[1]);
            screenquad();
            sm.vsmsigma = update.sigma;
        }

        glBindTexture(shadowatlastarget, shadowatlastex);
        if(usesmcomparemode()) setsmcomparemode();
        if(depthtest) glEnable(GL_DEPTH_TEST);
        if(cullface) glEnable(GL_CULL_FACE);
        if(blend) glEnable(GL_BLEND);
    }
    else
    {
        localvsmfailed = true;
        conoutf(CON_WARN, "Local variance shadow maps unavailable. Using hard local shadows.");
    }
    glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    localvsmupdates.setsize(0);
}

void rendershadowatlas(SunShadowDemand sunlight, bool deferlocals)
{
    renderer::hmm::profiletimer profiletimer(renderer::hmm::PROFILE_SHADOW);
    lightdebug::scope lighttimer(lightdebug::SHADOWATLAS);
    timer *smcputimer = begintimer("shadow map", false);
    const bool shared = renderer::profiling::recordingframe && profiletimer.share(renderer::profiling::SHADOWS, "shadow map");
    renderer::profiling::Timer smtimer("shadow map", renderer::profiling::SHADOWS, true, shared);

    bool atlasbound = false;
    if(debugshadowatlas)
    {
        bindshadowdepth(atlasbound);
        glClearDepth(0);
        if(shadowcolortex)
        {
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glClearColor(0, 0, 0, 0);
            glClear(GL_DEPTH_BUFFER_BIT | GL_COLOR_BUFFER_BIT);
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        }
        else glClear(GL_DEPTH_BUFFER_BIT);
        glClearDepth(1);
    }

    // sun light
    {
        lightdebug::scope atlastimer(lightdebug::ATLAS_SUN);
        rendercsmshadowmaps(sunlight, atlasbound);
    }

    // The occlusion-query pass already handled existing allocations. Only newly
    // packed lights need the second local-shadow pass when sminoq is active.
    int smoffset = shadowmaps.length();

    {
        lightdebug::scope atlastimer(lightdebug::ATLAS_PACK);
        packlights(deferlocals);
    }

    // point lights
    {
        lightdebug::scope atlastimer(lightdebug::ATLAS_LOCAL);
        rendershadowmaps(smoffset, atlasbound);
    }

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    filterlocalshadowmoments();

    if(shadowcolorclears.length() || shadowcolorblurs.length())
    {
        lightdebug::scope atlastimer(lightdebug::ATLAS_FILTER);
        filtershadowcolors(atlasbound);
    }

    {
        lightdebug::scope atlastimer(lightdebug::ATLAS_BATCH);
        batchlights();
    }

    smtimer.end();
    endtimer(smcputimer);
    profiletimer.finish();
    if(!drawtex) renderer::particles::preparelighting();
}

void beginshadowqueries()
{
    csmdeferred = false;
}

void renderqueryshadows(SunShadowDemand sunlight)
{
    if(shouldworkinoq())
    {
        inoq = true;

        if((csminoq || sminoq) && !debugshadowatlas)
        {
            renderer::hmm::profiletimer profiletimer(renderer::hmm::PROFILE_EARLY_SHADOW);
            const bool shared = renderer::profiling::recordingframe && profiletimer.share(renderer::profiling::SHADOWS);
            renderer::profiling::Scope gputimer(renderer::profiling::SHADOWS, !shared);
            bool atlasbound = false;
            if(csminoq) rendercsmshadowmaps(sunlight, atlasbound);
            if(sminoq) rendershadowmaps(0, atlasbound);
        }
        if(rhinoq) renderradiancehints();

        inoq = false;
    }
}

void binddeferredshadowatlas()
{
    glActiveTexture_(GL_TEXTURE4);
    glBindTexture(shadowatlastarget, shadowatlastex);
    if(usesmcomparemode()) setsmcomparemode(); else setsmnoncomparemode();
}

void binddeferredshadowauxtextures()
{
    if(useradiancehints()) loopi(4)
    {
        glActiveTexture_(GL_TEXTURE6 + i);
        glBindTexture(GL_TEXTURE_3D, rhtex[i]);
    }
    if(smalpha && alphashadow)
    {
        glActiveTexture_(GL_TEXTURE10);
        glBindTexture(GL_TEXTURE_RECTANGLE, renderedcsmstate() > 1 ? (smfilter ? shadowfiltertex : shadowcolortex) : shadowblanktex);
        glActiveTexture_(GL_TEXTURE11);
        glBindTexture(GL_TEXTURE_RECTANGLE, smfilter ? shadowfiltertex : shadowcolortex);
    }
}

void bindlocalshadowmoments()
{
    glActiveTexture_(GL_TEXTURE14);
    glBindTexture(GL_TEXTURE_RECTANGLE, localvsmtex);
}

void setdeferredshadowglobals()
{
    GLOBALPARAMF(shadowatlasscale, 1.0f/shadowatlaspacker.w, 1.0f/shadowatlaspacker.h);
}

void bindcsmpcsssampler()
{
    if(!csmpcsssampler)
    {
        glGenSamplers_(1, &csmpcsssampler);
        glSamplerParameteri_(csmpcsssampler, GL_TEXTURE_COMPARE_MODE, GL_NONE);
        glSamplerParameteri_(csmpcsssampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glSamplerParameteri_(csmpcsssampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glSamplerParameteri_(csmpcsssampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glSamplerParameteri_(csmpcsssampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glActiveTexture_(GL_TEXTURE13);
    glBindTexture(shadowatlastarget, shadowatlastex);
    glBindSampler_(13, csmpcsssampler);
}

void setupshadowresources()
{
    if(!shadowatlasfbo) setupshadowatlas();
    if(useradiancehints() && !rhfbo) setupradiancehints();
}
