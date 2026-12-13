#include "engine.h"
#include "lighting/deferred.h"
#include "lighting/lightprofile.h"
#include "lighting/lights.h"
#include "profiler.h"
#include "hmm.h"
#include "lighting/lighting.h"
#include "lighting/baking/lightmap.h"
#include "particles/particles.h"
#include "cortao.h"
#include "raytracing/raytracing.h"
#include "renderer.h"
#include "shadows/shadows.h"
#include "skylight.h"
#include "lighting/probes/probes.h"
#include "volumetrics.h"

namespace lightdebug
{
    static const char *names[NUMTIMERS] =
    {
        "collectlights", "packlights", "batchlights", "rendershadowatlas (inclusive)", "rendershadowmaps",
        "rendercsmshadowmaps", "filtershadowcolors", "renderlights", "renderradiancehints",
        "  batchshadowmapmodels", "  rendershadowmesh",
        "  rendershadowmodelbatches", "  setupshadowtransparent", "  clearshadowtransparent",
        "  rendershadowtransparent", "  cleanupshadowtransparent", "  clearbatchedmapmodels", "  glFlush",
        "  rendercsmshadowmaps", "  packlights", "  rendershadowmaps", "  filtershadowcolors", "  batchlights"
    };
    double elapsed[NUMTIMERS] = { 0 };
    static double displayed[NUMTIMERS] = { 0 };
    static int frames = 0, lastupdate = 0;

    static void reset()
    {
        loopi(NUMTIMERS) elapsed[i] = displayed[i] = 0;
        frames = 0;
        lastupdate = totalmillis;
    }

    VARF(debuglights, 0, 0, 3, reset());

}

void drawlighttimers()
{
    if(!lightdebug::debuglights) return;
    using namespace lightdebug;
    ++frames;
    if(totalmillis - lastupdate >= 200)
    {
        loopi(NUMTIMERS)
        {
            displayed[i] = elapsed[i] / frames;
            elapsed[i] = 0;
        }
        frames = 0;
        lastupdate = totalmillis;
    }
    draw_text("Light CPU ms/frame (200 ms average; nested times overlap)", FONTH, 4*FONTH);
    if(lightdebug::debuglights == 2)
    {
        draw_textf("%s: %.3f ms (inclusive)", FONTH, 5*FONTH, names[LOCALSHADOWS], displayed[LOCALSHADOWS]);
        loopi(ATLAS_SUN - SM_BATCH) draw_textf("%s: %.3f ms", FONTH, (6 + i)*FONTH, names[SM_BATCH + i], displayed[SM_BATCH + i]);
    }
    else if(lightdebug::debuglights == 3)
    {
        draw_textf("%s: %.3f ms", FONTH, 5*FONTH, names[SHADOWATLAS], displayed[SHADOWATLAS]);
        double subtotal = 0;
        loopi(NUMTIMERS - ATLAS_SUN)
        {
            subtotal += displayed[ATLAS_SUN + i];
            draw_textf("%s: %.3f ms", FONTH, (6 + i)*FONTH, names[ATLAS_SUN + i], displayed[ATLAS_SUN + i]);
        }
        draw_textf("  other atlas work / timer overhead: %.3f ms", FONTH, (6 + NUMTIMERS - ATLAS_SUN)*FONTH,
                   max(displayed[SHADOWATLAS] - subtotal, 0.0));
    }
    else loopi(SM_BATCH) draw_textf("%s: %.3f ms", FONTH, (5 + i)*FONTH, names[i], displayed[i]);
}

int gw = -1, gh = -1;
GLuint gfbo = 0, gdepthtex = 0, gcolortex = 0, gnormaltex = 0, gglowtex = 0, gdepthrb = 0, gstencilrb = 0;
static GLuint hmmshadowoffsettex = 0, mshmmshadowoffsettex = 0;

static bool usehmmshadowoffset()
{
    return hmm && !hmmshadowmaps && maxdrawbufs >= 5 && hasAFBO && hasTF;
}

static bool recordhmmshadowoffset()
{
    const bool physical = renderer::lighting::physical();
    return ((hmm && (!hmmshadowmaps || physical || renderer::lighting::baking::lightmapbakesignalmode())) ||
            renderer::lighting::probes::active()) &&
           maxdrawbufs >= 5 && hasAFBO && hasTF;
}

static bool recordreflectionavatar()
{
    return !drawtex && !isthirdperson() && renderer::raytracing::reflectionspending() && maxdrawbufs >= 5 && hasAFBO && hasTF;
}

GLuint reflectionavatarguide(bool multisampled)
{
    return !drawtex && !isthirdperson() ? (multisampled ? mshmmshadowoffsettex : hmmshadowoffsettex) : 0;
}

GLuint deferredshadowoffset(bool multisampled, bool physical)
{
    return (physical ? recordhmmshadowoffset() : usehmmshadowoffset()) ? (multisampled ? mshmmshadowoffsettex : hmmshadowoffsettex) : 0;
}

bool gdepthinit = false;
int scalew = -1, scaleh = -1;
GLuint scalefbo[2] = { 0, 0 }, scaletex[2] = { 0, 0 };
GLuint hdrfbo = 0, hdrtex = 0;
int hdrclear = 0;
GLuint refractfbo = 0, refracttex = 0;
GLenum hdrformat = 0, stencilformat = 0;
bool hdrfloat = false;
GLuint msfbo = 0, msdepthtex = 0, mscolortex = 0, msnormaltex = 0, msglowtex = 0, msdepthrb = 0, msstencilrb = 0, mshdrfbo = 0, mshdrtex = 0, msrefractfbo = 0, msrefracttex = 0;
vector<vec2> msaapositions;
int aow = -1, aoh = -1;
GLuint aofbo[4] = { 0, 0, 0, 0 }, aotex[4] = { 0, 0, 0, 0 }, aonoisetex = 0;
matrix4 eyematrix, worldmatrix, linearworldmatrix, screenmatrix;
vec4 curradialfog(0, 0, 0, 0);

extern int amd_pf_bug;

int gethdrformat(int prec, int fallback)
{
    if(prec >= 3 && hasTF) return GL_RGB16F;
    if(prec >= 2 && hasPF && !amd_pf_bug) return GL_R11F_G11F_B10F;
    if(prec >= 1) return GL_RGB10;
    return fallback;
}

extern int ao, aobackend, aotaps, aoreduce, aoreducedepth, aonoise, aobilateral, aobilateralupscale, aopackdepth, aodepthformat, aoprec,
           aoderivnormal;
static Shader *bilateralshader[2] = { NULL, NULL };

Shader *loadbilateralshader(int pass)
{
    if(!aobilateral) return nullshader;

    string opts;
    int optslen = 0;

    bool linear = aoreducedepth && (aoreduce || aoreducedepth > 1),
         upscale = aoreduce && aobilateralupscale,
         reduce = aoreduce && (upscale || (!linear && !aopackdepth));
    if(reduce)
    {
        opts[optslen++] = 'r';
        opts[optslen++] = '0' + aoreduce;
    }
    if(upscale) opts[optslen++] = 'u';
    else if(linear) opts[optslen++] = 'l';
    if(aopackdepth) opts[optslen++] = 'p';
    opts[optslen] = '\0';

    defformatstring(name, "bilateral%c%s%d", 'x' + pass, opts, aobilateral);
    return generateshader(name, "bilateralshader \"%s\" %d %d", opts, aobilateral, reduce ? aoreduce : 0);
}

void loadbilateralshaders()
{
    loopk(2) bilateralshader[k] = loadbilateralshader(k);
}

void clearbilateralshaders()
{
    loopk(2) bilateralshader[k] = NULL;
}

void setbilateralparams(int radius, float depth)
{
    float sigma = blursigma*2*radius;
    LOCALPARAMF(bilateralparams, 1.0f/(M_LN2*2*sigma*sigma), 1.0f/(M_LN2*depth*depth));
}

void setbilateralshader(int radius, int pass, float depth)
{
    bilateralshader[pass]->set();
    setbilateralparams(radius, depth);
}

static Shader *ambientobscuranceshader = NULL;
bool cortaoactive = false;
static bool aoready = false;

Shader *loadambientobscuranceshader()
{
    string opts;
    int optslen = 0;

    bool linear = aoreducedepth && (aoreduce || aoreducedepth > 1);
    if(linear) opts[optslen++] = 'l';
    if(aoderivnormal) opts[optslen++] = 'd';
    if(aobilateral && aopackdepth) opts[optslen++] = 'p';
    opts[optslen] = '\0';

    defformatstring(name, "ambientobscurance%s%d", opts, aotaps);
    return generateshader(name, "ambientobscuranceshader \"%s\" %d", opts, aotaps);
}

void loadaoshaders()
{
    ambientobscuranceshader = loadambientobscuranceshader();
}

void clearaoshaders()
{
    ambientobscuranceshader = NULL;
}

void setupao(int w, int h)
{
    if(aobackend && renderer::cortao::init(w, h, msaasamples != 0))
    {
        cortaoactive = true;
        aow = w;
        aoh = h;
        return;
    }
    cortaoactive = false;
    int sw = w>>aoreduce, sh = h>>aoreduce;

    if(sw == aow && sh == aoh) return;

    aow = sw;
    aoh = sh;

    if(!aonoisetex) glGenTextures(1, &aonoisetex);
    bvec *noise = new bvec[(1<<aonoise)*(1<<aonoise)];
    loopk((1<<aonoise)*(1<<aonoise)) noise[k] = bvec(vec(rndscale(2)-1, rndscale(2)-1, 0).normalize());
    createtexture(aonoisetex, 1<<aonoise, 1<<aonoise, noise, 0, 0, GL_RGB, GL_TEXTURE_2D);
    delete[] noise;

    bool upscale = aoreduce && aobilateral && aobilateralupscale;
    GLenum format = aoprec && hasTRG ? GL_R8 : GL_RGBA8,
           packformat = aobilateral && aopackdepth ? (aodepthformat ? GL_RG16F : GL_RGBA8) : format;
    int packfilter = upscale && aopackdepth && !aodepthformat ? 0 : 1;
    loopi(upscale ? 3 : 2)
    {
        if(!aotex[i]) glGenTextures(1, &aotex[i]);
        if(!aofbo[i]) glGenFramebuffers_(1, &aofbo[i]);
        createtexture(aotex[i], upscale && i ? w : aow, upscale && i >= 2 ? h : aoh, NULL, 3, i < 2 ? packfilter : 1, i < 2 ? packformat : format, GL_TEXTURE_RECTANGLE);
        glBindFramebuffer_(GL_FRAMEBUFFER, aofbo[i]);
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, aotex[i], 0);
        if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            fatal("failed allocating AO buffer!");
        if(!upscale && packformat == GL_RG16F)
        {
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
        }
    }

    if(aoreducedepth && (aoreduce || aoreducedepth > 1))
    {
        if(!aotex[3]) glGenTextures(1, &aotex[3]);
        if(!aofbo[3]) glGenFramebuffers_(1, &aofbo[3]);
        createtexture(aotex[3], aow, aoh, NULL, 3, 0, aodepthformat > 1 ? GL_R32F : (aodepthformat ? GL_R16F : GL_RGBA8), GL_TEXTURE_RECTANGLE);
        glBindFramebuffer_(GL_FRAMEBUFFER, aofbo[3]);
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, aotex[3], 0);
        if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            fatal("failed allocating AO buffer!");
    }

    glBindFramebuffer_(GL_FRAMEBUFFER, 0);

    loadaoshaders();
    loadbilateralshaders();
}

void cleanupao()
{
    renderer::cortao::cleanup();
    cortaoactive = false;
    aoready = false;
    loopi(4) if(aofbo[i]) { glDeleteFramebuffers_(1, &aofbo[i]); aofbo[i] = 0; }
    loopi(4) if(aotex[i]) { glDeleteTextures(1, &aotex[i]); aotex[i] = 0; }
    if(aonoisetex) { glDeleteTextures(1, &aonoisetex); aonoisetex = 0; }
    aow = aoh = -1;

    clearaoshaders();
    clearbilateralshaders();
}

VARFP(ao, 0, 1, 1, { cleanupao(); cleardeferredlightshaders(); });
VARFP(aobackend, 0, 0, 1, { cleanupao(); cleardeferredlightshaders(); });
FVARR(aoradius, 0, 5, 256);
FVAR(aocutoff, 0, 2.0f, 1e3f);
FVARR(aodark, 1e-3f, 11.0f, 1e3f);
FVARR(aosharp, 1e-3f, 1, 1e3f);
FVAR(aoprefilterdepth, 0, 1, 1e3f);
FVARR(aomin, 0, 0.25f, 1);
VARFR(aosun, 0, 1, 1, cleardeferredlightshaders());
FVARR(aosunmin, 0, 0.5f, 1);
VARP(aoblur, 0, 4, 7);
VARP(aoiter, 0, 0, 4);
VARFP(aoreduce, 0, 1, 2, cleanupao());
VARF(aoreducedepth, 0, 1, 2, cleanupao());
VARFP(aofloatdepth, 0, 1, 2, initwarning("AO setup", INIT_LOAD, CHANGE_SHADERS));
VARFP(aoprec, 0, 1, 1, cleanupao());
VAR(aodepthformat, 1, 0, 0);
VARF(aonoise, 0, 5, 8, cleanupao());
VARFP(aobilateral, 0, 3, 10, cleanupao());
FVARP(aobilateraldepth, 0, 4, 1e3f);
VARFP(aobilateralupscale, 0, 0, 1, cleanupao());
VARF(aopackdepth, 0, 1, 1, cleanupao());
VARFP(aotaps, 1, 5, 12, cleanupao());
VARF(aoderivnormal, 0, 0, 1, cleanupao());
VAR(aoderiv, -1, 1, 1);
VAR(debugao, 0, 0, 1);

void initao()
{
    aodepthformat = aofloatdepth && hasTRG && hasTF ? aofloatdepth : 0;
}

void viewao()
{
    bool cortaodebug = renderer::cortao::debugenabled();
    if(cortaodebug && (!ao || !cortaoactive))
    {
        SETSHADER(hudnotexture);
        gle::colorf(0.15f, 0.0f, 0.0f);
        debugquad(0, 0, hudw, hudh);
        gle::colorf(1, 1, 1);
        draw_text("CORTAO debug unavailable: enable AO and select aobackend 1", FONTH/2, FONTH/2);
        return;
    }
    if(!ao) return;
    int w = cortaodebug ? hudw : min(hudw, hudh)/2, h = cortaodebug ? hudh : (w*hudh)/hudw;
    if(!setdebugshader("hudrect")) return;
    gle::colorf(1, 1, 1);
    glBindTexture(GL_TEXTURE_RECTANGLE, cortaoactive ? renderer::cortao::debugtexture() : (aotex[2] ? aotex[2] : aotex[0]));
    int tw = cortaoactive ? vieww : (aotex[2] ? gw : aow), th = cortaoactive ? viewh : (aotex[2] ? gh : aoh);
    debugquad(0, 0, w, h, 0, 0, tw, th);
    if(cortaodebug) draw_textf("CORTAO: %s", FONTH/2, FONTH/2, renderer::cortao::debugname());
}

void renderao()
{
    aoready = false;
    if(!ao || aow <= 0 || aoh <= 0) return;

    if(cortaoactive)
    {
        if(!renderer::cortao::render(msaasamples ? msdepthtex : gdepthtex, msaasamples ? msnormaltex : gnormaltex, msaasamples != 0,
                                     gdepthformat, vieww, viewh, projmatrix, invprojmatrix, cammatrix, invcammatrix, screenmatrix,
                                     matrix3(cammatrix), nearplane, float(farplane)))
        {
            cleanupao();
            setupao(gw, gh);
            if(!cortaoactive) renderao();
            return;
        }
        glBindFramebuffer_(GL_FRAMEBUFFER, msaasamples ? msfbo : gfbo);
        glViewport(0, 0, vieww, viewh);
        aoready = true;
        return;
    }

    renderer::profiling::Timer aotimer("ambient obscurance", renderer::profiling::AMBIENT_OCCLUSION);

    if(msaasamples) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
    else glBindTexture(GL_TEXTURE_RECTANGLE, gdepthtex);

    bool linear = aoreducedepth && (aoreduce || aoreducedepth > 1);
    float xscale = eyematrix.a.x, yscale = eyematrix.b.y;
    if(linear)
    {
        glBindFramebuffer_(GL_FRAMEBUFFER, aofbo[3]);
        glViewport(0, 0, aow, aoh);
        SETSHADER(linearizedepth);
        screenquad(vieww, viewh);

        xscale *= float(vieww)/aow;
        yscale *= float(viewh)/aoh;

        glBindTexture(GL_TEXTURE_RECTANGLE, aotex[3]);
    }

    ambientobscuranceshader->set();

    glBindFramebuffer_(GL_FRAMEBUFFER, aofbo[0]);
    glViewport(0, 0, aow, aoh);
    glActiveTexture_(GL_TEXTURE1);
    if(aoderivnormal)
    {
        if(msaasamples) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
        else glBindTexture(GL_TEXTURE_RECTANGLE, gdepthtex);
    }
    else
    {
        if(msaasamples) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msnormaltex);
        else glBindTexture(GL_TEXTURE_RECTANGLE, gnormaltex);
        LOCALPARAM(normalmatrix, matrix3(cammatrix));
    }
    glActiveTexture_(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, aonoisetex);
    glActiveTexture_(GL_TEXTURE0);

    LOCALPARAMF(tapparams, aoradius*eyematrix.d.z/xscale, aoradius*eyematrix.d.z/yscale, aoradius*aoradius*aocutoff*aocutoff);
    LOCALPARAMF(contrastparams, (2.0f*aodark)/aotaps, aosharp);
    LOCALPARAMF(offsetscale, xscale/eyematrix.d.z, yscale/eyematrix.d.z, eyematrix.d.x/eyematrix.d.z, eyematrix.d.y/eyematrix.d.z);
    LOCALPARAMF(prefilterdepth, aoprefilterdepth);

    if(aoderiv >= 0) glHint(GL_FRAGMENT_SHADER_DERIVATIVE_HINT, aoderiv ? GL_NICEST : GL_FASTEST);
    screenquad(vieww, viewh, aow/float(1<<aonoise), aoh/float(1<<aonoise));
    if(aoderiv >= 0) glHint(GL_FRAGMENT_SHADER_DERIVATIVE_HINT, GL_DONT_CARE);

    if(aobilateral)
    {
        if(aoreduce && aobilateralupscale) loopi(2)
        {
            setbilateralshader(aobilateral, i, aobilateraldepth);
            glBindFramebuffer_(GL_FRAMEBUFFER, aofbo[i+1]);
            glViewport(0, 0, vieww, i ? viewh : aoh);
            glBindTexture(GL_TEXTURE_RECTANGLE, aotex[i]);
            glActiveTexture_(GL_TEXTURE1);
            if(msaasamples) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
            else glBindTexture(GL_TEXTURE_RECTANGLE, gdepthtex);
            glActiveTexture_(GL_TEXTURE0);
            screenquad(vieww, viewh, i ? vieww : aow, aoh);
        }
        else loopi(2 + 2*aoiter)
        {
            setbilateralshader(aobilateral, i%2, aobilateraldepth);
            glBindFramebuffer_(GL_FRAMEBUFFER, aofbo[(i+1)%2]);
            glViewport(0, 0, aow, aoh);
            glBindTexture(GL_TEXTURE_RECTANGLE, aotex[i%2]);
            glActiveTexture_(GL_TEXTURE1);
            if(linear) glBindTexture(GL_TEXTURE_RECTANGLE, aotex[3]);
            else if(msaasamples) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
            else glBindTexture(GL_TEXTURE_RECTANGLE, gdepthtex);
            glActiveTexture_(GL_TEXTURE0);
            screenquad(vieww, viewh);
        }
    }
    else if(aoblur)
    {
        float blurweights[MAXBLURRADIUS+1], bluroffsets[MAXBLURRADIUS+1];
        setupblurkernel(aoblur, blurweights, bluroffsets);
        loopi(2 + 2*aoiter)
        {
            glBindFramebuffer_(GL_FRAMEBUFFER, aofbo[(i+1)%2]);
            glViewport(0, 0, aow, aoh);
            setblurshader(i%2, 1, aoblur, blurweights, bluroffsets, GL_TEXTURE_RECTANGLE);
            glBindTexture(GL_TEXTURE_RECTANGLE, aotex[i%2]);
            screenquad(aow, aoh);
        }
    }

    glBindFramebuffer_(GL_FRAMEBUFFER, msaasamples ? msfbo : gfbo);
    glViewport(0, 0, vieww, viewh);

    aotimer.end();
    aoready = true;
}

GLuint ambientocclusiontexture(vec &params)
{
    params = vec(0, 0, 1);
    if(!ao || !aoready || drawtex || (editmode && fullbright)) return 0;
    const GLuint texture = cortaoactive ? renderer::cortao::outputtexture() : (aotex[2] ? aotex[2] : aotex[0]);
    if(!texture) return 0;
    const bool native = cortaoactive || aotex[2];
    params = vec(native ? 1.0f : float(aow)/vieww, native ? 1.0f : float(aoh)/viewh, aomin);
    return texture;
}

void cleanupscale()
{
    loopi(2) if(scalefbo[i]) { glDeleteFramebuffers_(1, &scalefbo[i]); scalefbo[i] = 0; }
    loopi(2) if(scaletex[i]) { glDeleteTextures(1, &scaletex[i]); scaletex[i] = 0; }
    scalew = scaleh = -1;
}

extern int gscalecubic, gscalenearest;

void setupscale(int sw, int sh, int w, int h)
{
    scalew = w;
    scaleh = h;

    loopi(gscalecubic ? 2 : 1)
    {
        if(!scaletex[i]) glGenTextures(1, &scaletex[i]);
        if(!scalefbo[i]) glGenFramebuffers_(1, &scalefbo[i]);

        glBindFramebuffer_(GL_FRAMEBUFFER, scalefbo[i]);

        createtexture(scaletex[i], sw, i ? h : sh, NULL, 3, gscalecubic || !gscalenearest ? 1 : 0, GL_RGB, GL_TEXTURE_RECTANGLE);

        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, scaletex[i], 0);
        if(!i) bindgdepth();

        if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            fatal("failed allocating scale buffer!");
    }

    glBindFramebuffer_(GL_FRAMEBUFFER, 0);

    if(gscalecubic)
    {
        useshaderbyname("scalecubicx");
        useshaderbyname("scalecubicy");
    }
}

GLuint shouldscale()
{
    return scalefbo[0];
}

void doscale(GLuint outfbo)
{
    if(!scaletex[0]) return;

    renderer::profiling::Timer scaletimer("scaling", renderer::profiling::POST_PROCESSING);

    if(gscalecubic)
    {
        glBindFramebuffer_(GL_FRAMEBUFFER, scalefbo[1]);
        glViewport(0, 0, gw, hudh);
        glBindTexture(GL_TEXTURE_RECTANGLE, scaletex[0]);
        SETSHADER(scalecubicy);
        screenquad(gw, gh);
        glBindFramebuffer_(GL_FRAMEBUFFER, outfbo);
        glViewport(0, 0, hudw, hudh);
        glBindTexture(GL_TEXTURE_RECTANGLE, scaletex[1]);
        SETSHADER(scalecubicx);
        screenquad(gw, hudh);
    }
    else
    {
        glBindFramebuffer_(GL_FRAMEBUFFER, outfbo);
        glViewport(0, 0, hudw, hudh);
        glBindTexture(GL_TEXTURE_RECTANGLE, scaletex[0]);
        SETSHADER(scalelinear);
        screenquad(gw, gh);
    }

    scaletimer.end();
}

VARFP(glineardepth, 0, 0, 3, initwarning("g-buffer setup", INIT_LOAD, CHANGE_SHADERS));
VAR(gdepthformat, 1, 0, 0);
VARF(gstencil, 0, 0, 1, initwarning("g-buffer setup", INIT_LOAD, CHANGE_SHADERS));
VARF(gdepthstencil, 0, 2, 2, initwarning("g-buffer setup", INIT_LOAD, CHANGE_SHADERS));
VAR(ghasstencil, 1, 0, 0);
VARFP(msaa, 0, 0, 16, initwarning("MSAA setup", INIT_LOAD, CHANGE_SHADERS));
VARF(msaadepthstencil, 0, 2, 2, initwarning("MSAA setup", INIT_LOAD, CHANGE_SHADERS));
VARF(msaastencil, 0, 0, 1, initwarning("MSAA setup", INIT_LOAD, CHANGE_SHADERS));
VARF(msaaedgedetect, 0, 1, 1, cleanupgbuffer());
VARFP(msaalineardepth, -1, -1, 3, initwarning("MSAA setup", INIT_LOAD, CHANGE_SHADERS));
VAR(msaamaxsamples, 1, 0, 0);
VAR(msaamaxdepthtexsamples, 1, 0, 0);
VAR(msaamaxcolortexsamples, 1, 0, 0);
VAR(msaaminsamples, 1, 0, 0);
VAR(msaasamples, 1, 0, 0);
VAR(msaalight, 1, 0, 0);
VARF(msaapreserve, -1, 0, 1, initwarning("MSAA setup", INIT_LOAD, CHANGE_SHADERS));

void checkmsaasamples()
{
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, tex);

    GLint samples;
    glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, msaaminsamples, GL_RGBA8, 1, 1, GL_TRUE);
    glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_SAMPLES, &samples);
    msaasamples = samples;

    glDeleteTextures(1, &tex);
}

void initgbuffer()
{
    msaamaxsamples = msaamaxdepthtexsamples = msaamaxcolortexsamples = msaaminsamples = msaasamples = msaalight = 0;
    msaapositions.setsize(0);

    if(hasFBMS && hasFBB && hasTMS)
    {
        GLint val;
        glGetIntegerv(GL_MAX_SAMPLES, &val);
        msaamaxsamples = val;
        glGetIntegerv(GL_MAX_DEPTH_TEXTURE_SAMPLES, &val);
        msaamaxdepthtexsamples = val;
        glGetIntegerv(GL_MAX_COLOR_TEXTURE_SAMPLES, &val);
        msaamaxcolortexsamples = val;
    }

    int maxsamples = min(msaamaxsamples, msaamaxcolortexsamples), reqsamples = min(msaa, maxsamples);
    if(reqsamples >= 2)
    {
        msaaminsamples = 2;
        while(msaaminsamples*2 <= reqsamples) msaaminsamples *= 2;
    }

    int lineardepth = glineardepth;
    if(msaaminsamples)
    {
        if(msaamaxdepthtexsamples < msaaminsamples)
        {
            if(msaalineardepth > 0) lineardepth = msaalineardepth;
            else if(!lineardepth) lineardepth = 1;
        }
        else if(msaalineardepth >= 0) lineardepth = msaalineardepth;
    }

    if(lineardepth > 1 && (!hasAFBO || !hasTF || !hasTRG)) gdepthformat = 1;
    else gdepthformat = lineardepth;

    if(msaaminsamples)
    {
        ghasstencil = (msaadepthstencil > 1 || (msaadepthstencil && gdepthformat)) && hasDS ? 2 : (msaastencil ? 1 : 0);

        checkmsaasamples();

        if(msaapreserve >= 0) msaalight = hasMSS ? 3 : (msaasamples==2 ? 2 : msaapreserve);
    }
    else ghasstencil = (gdepthstencil > 1 || (gdepthstencil && gdepthformat)) && hasDS ? 2 : (gstencil ? 1 : 0);

    initao();
}

VARF(forcepacknorm, 0, 0, 1, initwarning("g-buffer setup", INIT_LOAD, CHANGE_SHADERS));

bool usepacknorm() { return forcepacknorm || msaasamples || !useavatarmask(); }
ICOMMAND(usepacknorm, "", (), intret(usepacknorm() ? 1 : 0));

void maskgbuffer(const char *mask)
{
    GLenum drawbufs[5];
    int numbufs = 0;
    while(*mask) switch(*mask++)
    {
        case 'c': drawbufs[numbufs++] = GL_COLOR_ATTACHMENT0; break;
        case 'n': drawbufs[numbufs++] = GL_COLOR_ATTACHMENT1; break;
        case 'd': if(gdepthformat) drawbufs[numbufs++] = GL_COLOR_ATTACHMENT3; break;
        case 'g': drawbufs[numbufs++] = GL_COLOR_ATTACHMENT2; break;
        case 's':
            if(recordhmmshadowoffset() || recordreflectionavatar())
            {
                // The shadow offset shader output stays at location 4 in every G-buffer layout.
                while(numbufs < 4) drawbufs[numbufs++] = GL_NONE;
                drawbufs[numbufs++] = GL_COLOR_ATTACHMENT4;
            }
            break;
    }
    glDrawBuffers_(numbufs, drawbufs);
}

static void setuphmmshadowoffset(bool multisampled, int w, int h)
{
    GLuint &tex = multisampled ? mshmmshadowoffsettex : hmmshadowoffsettex;
    GLenum target = multisampled ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
    if(!tex) glGenTextures(1, &tex);
    if(multisampled)
    {
        glBindTexture(target, tex);
        glTexImage2DMultisample_(target, msaasamples, GL_RGBA16F, w, h, GL_TRUE);
    }
    else createtexture(tex, w, h, NULL, 3, 0, GL_RGBA16F, target);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT4, target, tex, 0);
}

static void preparehmmshadowoffset(bool multisampled, bool clear)
{
    if(!recordhmmshadowoffset() && !recordreflectionavatar()) return;
    if(!(multisampled ? mshmmshadowoffsettex : hmmshadowoffsettex))
    {
        setuphmmshadowoffset(multisampled, gw, gh);
        clear = true;
    }
    if(clear)
    {
        glDrawBuffer(GL_COLOR_ATTACHMENT4);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
    }
}

extern int hdrprec, gscale;

void cleanupmsbuffer()
{
    if(msfbo) { glDeleteFramebuffers_(1, &msfbo); msfbo = 0; }
    if(mshmmshadowoffsettex) { glDeleteTextures(1, &mshmmshadowoffsettex); mshmmshadowoffsettex = 0; }
    if(msdepthtex) { glDeleteTextures(1, &msdepthtex); msdepthtex = 0; }
    if(mscolortex) { glDeleteTextures(1, &mscolortex); mscolortex = 0; }
    if(msnormaltex) { glDeleteTextures(1, &msnormaltex); msnormaltex = 0; }
    if(msglowtex) { glDeleteTextures(1, &msglowtex); msglowtex = 0; }
    if(msstencilrb) { glDeleteRenderbuffers_(1, &msstencilrb); msstencilrb = 0; }
    if(msdepthrb) { glDeleteRenderbuffers_(1, &msdepthrb); msdepthrb = 0; }
    if(mshdrfbo) { glDeleteFramebuffers_(1, &mshdrfbo); mshdrfbo = 0; }
    if(mshdrtex) { glDeleteTextures(1, &mshdrtex); mshdrtex = 0; }
    if(msrefractfbo) { glDeleteFramebuffers_(1, &msrefractfbo); msrefractfbo = 0; }
    if(msrefracttex) { glDeleteTextures(1, &msrefracttex); msrefracttex = 0; }
}

void bindmsdepth()
{
    if(gdepthformat)
    {
        glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, msdepthrb);
        if(ghasstencil > 1) glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, msdepthrb);
        else if(msaalight && ghasstencil) glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, msstencilrb);
    }
    else
    {
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D_MULTISAMPLE, msdepthtex, 0);
        if(ghasstencil > 1) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D_MULTISAMPLE, msdepthtex, 0);
        else if(msaalight && ghasstencil) glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, msstencilrb);
    }
}

void setupmsbuffer(int w, int h)
{
    if(!msfbo) glGenFramebuffers_(1, &msfbo);

    glBindFramebuffer_(GL_FRAMEBUFFER, msfbo);

    stencilformat = ghasstencil > 1 ? GL_DEPTH24_STENCIL8 : (ghasstencil ? GL_STENCIL_INDEX8 : 0);

    if(gdepthformat)
    {
        if(!msdepthrb) glGenRenderbuffers_(1, &msdepthrb);
        glBindRenderbuffer_(GL_RENDERBUFFER, msdepthrb);
        glRenderbufferStorageMultisample_(GL_RENDERBUFFER, msaasamples, ghasstencil > 1 ? stencilformat : GL_DEPTH_COMPONENT24, w, h);
        glBindRenderbuffer_(GL_RENDERBUFFER, 0);
    }
    if(msaalight && ghasstencil == 1)
    {
        if(!msstencilrb) glGenRenderbuffers_(1, &msstencilrb);
        glBindRenderbuffer_(GL_RENDERBUFFER, msstencilrb);
        glRenderbufferStorageMultisample_(GL_RENDERBUFFER, msaasamples, GL_STENCIL_INDEX8, w, h);
        glBindRenderbuffer_(GL_RENDERBUFFER, 0);
    }

    if(!msdepthtex) glGenTextures(1, &msdepthtex);
    if(!mscolortex) glGenTextures(1, &mscolortex);
    if(!msnormaltex) glGenTextures(1, &msnormaltex);

    maskgbuffer(msaalight ? "cndg" : "cnd");

    static const GLenum depthformats[] = { GL_RGBA8, GL_R16F, GL_R32F };
    GLenum depthformat = gdepthformat ? depthformats[gdepthformat-1] : (ghasstencil > 1 ? stencilformat : GL_DEPTH_COMPONENT24);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
    glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, msaasamples, depthformat, w, h, GL_TRUE);

    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mscolortex);
    glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, msaasamples, GL_RGBA8, w, h, GL_TRUE);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msnormaltex);
    glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, msaasamples, GL_RGBA8, w, h, GL_TRUE);
    if(msaalight)
    {
        if(!msglowtex) glGenTextures(1, &msglowtex);
        glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msglowtex);
        glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, msaasamples, hasAFBO ? hdrformat : GL_RGBA8, w, h, GL_TRUE);
    }

    bindmsdepth();
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mscolortex, 0);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D_MULTISAMPLE, msnormaltex, 0);
    if(msaalight) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D_MULTISAMPLE, msglowtex, 0);
    if(gdepthformat) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT3, GL_TEXTURE_2D_MULTISAMPLE, msdepthtex, 0);
    if(mshmmshadowoffsettex) setuphmmshadowoffset(true, w, h);

    if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {
        if(msaalight && hasAFBO)
        {
            glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msglowtex);
            glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, msaasamples, GL_RGBA8, w, h, GL_TRUE);
            glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D_MULTISAMPLE, msglowtex, 0);
            if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                fatal("failed allocating MSAA g-buffer!");
        }
        else fatal("failed allocating MSAA g-buffer!");
    }

    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | (ghasstencil ? GL_STENCIL_BUFFER_BIT : 0));

    msaapositions.setsize(0);
    loopi(msaasamples)
    {
        GLfloat vals[2];
        glGetMultisamplefv_(GL_SAMPLE_POSITION, i, vals);
        msaapositions.add(vec2(vals[0], vals[1]));
    }

    if(msaalight)
    {
        if(!mshdrtex) glGenTextures(1, &mshdrtex);
        if(!mshdrfbo) glGenFramebuffers_(1, &mshdrfbo);

        glBindFramebuffer_(GL_FRAMEBUFFER, mshdrfbo);

        bindmsdepth();

        hdrformat = 0;
        for(int prec = hdrprec; prec >= 0; prec--)
        {
            GLenum format = gethdrformat(prec);
            glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mshdrtex);
            glGetError();
            glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, msaasamples, format, w, h, GL_TRUE);
            if(glGetError() == GL_NO_ERROR)
            {
                glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mshdrtex, 0);
                if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
                {
                    hdrformat = format;
                    break;
                }
            }
        }

        if(!hdrformat || glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            fatal("failed allocating MSAA HDR buffer!");

        if(!msrefracttex) glGenTextures(1, &msrefracttex);
        if(!msrefractfbo) glGenFramebuffers_(1, &msrefractfbo);

        glBindFramebuffer_(GL_FRAMEBUFFER, msrefractfbo);

        glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msrefracttex);
        glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, msaasamples, GL_RGB, w, h, GL_TRUE);

        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, msrefracttex, 0);
        bindmsdepth();

        if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            fatal("failed allocating MSAA refraction buffer!");
    }

    glBindFramebuffer_(GL_FRAMEBUFFER, 0);

    useshaderbyname("msaaedgedetect");
    useshaderbyname("msaaresolve");
    if(!msaalight) useshaderbyname("msaaresolvedepth");
}

void bindgdepth()
{
    if(gdepthformat || msaalight)
    {
        glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, gdepthrb);
        if(ghasstencil > 1) glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, gdepthrb);
        else if(!msaalight || ghasstencil) glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, gstencilrb);
    }
    else
    {
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_RECTANGLE, gdepthtex, 0);
        if(ghasstencil > 1) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_RECTANGLE, gdepthtex, 0);
        else if(ghasstencil) glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, gstencilrb);
    }
}

void setupgbuffer()
{
    int sw = renderw, sh = renderh;
    if(gscale != 100)
    {
        sw = max((renderw*gscale + 99)/100, 1);
        sh = max((renderh*gscale + 99)/100, 1);
    }

    if(gw == sw && gh == sh && ((sw == hudw && sh == hudh && !scalefbo[0]) || (scalew == hudw && scaleh == hudh))) return;

    renderer::particles::cleanuptransparency();
    renderer::particles::detail::cleanupdistortion();
    cleanupscale();
    cleanupao();
    cleanupvolumetric();
    cleanupaa();
    cleanuppostfx();

    gw = sw;
    gh = sh;

    hdrformat = gethdrformat(hdrprec);
    stencilformat = ghasstencil > 1 ? GL_DEPTH24_STENCIL8 : (ghasstencil ? GL_STENCIL_INDEX8 : 0);

    if(msaasamples) setupmsbuffer(gw, gh);

    hdrfloat = floatformat(hdrformat);
    hdrclear = 3;
    gdepthinit = false;

    if(gdepthformat || msaalight)
    {
        if(!gdepthrb) glGenRenderbuffers_(1, &gdepthrb);
        glBindRenderbuffer_(GL_RENDERBUFFER, gdepthrb);
        glRenderbufferStorage_(GL_RENDERBUFFER, ghasstencil > 1 ? stencilformat : GL_DEPTH_COMPONENT24, gw, gh);
        glBindRenderbuffer_(GL_RENDERBUFFER, 0);
    }
    if(!msaalight && ghasstencil == 1)
    {
        if(!gstencilrb) glGenRenderbuffers_(1, &gstencilrb);
        glBindRenderbuffer_(GL_RENDERBUFFER, gstencilrb);
        glRenderbufferStorage_(GL_RENDERBUFFER, GL_STENCIL_INDEX8, gw, gh);
        glBindRenderbuffer_(GL_RENDERBUFFER, 0);
    }

    if(!msaalight)
    {
        if(!gdepthtex) glGenTextures(1, &gdepthtex);
        if(!gcolortex) glGenTextures(1, &gcolortex);
        if(!gnormaltex) glGenTextures(1, &gnormaltex);
        if(!gglowtex) glGenTextures(1, &gglowtex);
        if(!gfbo) glGenFramebuffers_(1, &gfbo);

        glBindFramebuffer_(GL_FRAMEBUFFER, gfbo);

        maskgbuffer("cndg");

        static const GLenum depthformats[] = { GL_RGBA8, GL_R16F, GL_R32F };
        GLenum depthformat = gdepthformat ? depthformats[gdepthformat-1] : (ghasstencil > 1 ? stencilformat : GL_DEPTH_COMPONENT24);
        createtexture(gdepthtex, gw, gh, NULL, 3, 0, depthformat, GL_TEXTURE_RECTANGLE);

        createtexture(gcolortex, gw, gh, NULL, 3, 0, GL_RGBA8, GL_TEXTURE_RECTANGLE);
        createtexture(gnormaltex, gw, gh, NULL, 3, 0, GL_RGBA8, GL_TEXTURE_RECTANGLE);
        createtexture(gglowtex, gw, gh, NULL, 3, 0, hasAFBO ? hdrformat : GL_RGBA8, GL_TEXTURE_RECTANGLE);

        bindgdepth();
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, gcolortex, 0);
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_RECTANGLE, gnormaltex, 0);
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_RECTANGLE, gglowtex, 0);
        if(gdepthformat) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT3, GL_TEXTURE_RECTANGLE, gdepthtex, 0);
        if(hmmshadowoffsettex) setuphmmshadowoffset(false, gw, gh);

        if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        {
            if(hasAFBO)
            {
                createtexture(gglowtex, gw, gh, NULL, 3, 0, GL_RGBA8, GL_TEXTURE_RECTANGLE);
                glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_RECTANGLE, gglowtex, 0);
                if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    fatal("failed allocating g-buffer!");
            }
            else fatal("failed allocating g-buffer!");
        }

        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | (ghasstencil ? GL_STENCIL_BUFFER_BIT : 0));
    }

    if(!hdrtex) glGenTextures(1, &hdrtex);
    if(!hdrfbo) glGenFramebuffers_(1, &hdrfbo);

    glBindFramebuffer_(GL_FRAMEBUFFER, hdrfbo);

    createtexture(hdrtex, gw, gh, NULL, 3, 1, hdrformat, GL_TEXTURE_RECTANGLE);

    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, hdrtex, 0);
    bindgdepth();

    if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        fatal("failed allocating HDR buffer!");

    if(!msaalight)
    {
        if(!refracttex) glGenTextures(1, &refracttex);
        if(!refractfbo) glGenFramebuffers_(1, &refractfbo);

        glBindFramebuffer_(GL_FRAMEBUFFER, refractfbo);

        createtexture(refracttex, gw, gh, NULL, 3, 0, GL_RGB, GL_TEXTURE_RECTANGLE);

        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, refracttex, 0);
        bindgdepth();

        if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            fatal("failed allocating refraction buffer!");
    }

    glBindFramebuffer_(GL_FRAMEBUFFER, 0);

    if(gw != hudw || gh != hudh) setupscale(gw, gh, hudw, hudh);
}

static void cleanupreflectionreceivers();
static void cleanupmateriallayers();

void cleanupgbuffer()
{
    renderer::lighting::cleanuptemporal();
    renderer::lighting::cleanupsignals();
    cleanupreflectionreceivers();
    cleanupmateriallayers();
    renderer::raytracing::cleanupreflections();
    renderer::particles::cleanuptransparency();
    renderer::particles::detail::cleanupdistortion();
    renderer::cleanup();
    if(gfbo) { glDeleteFramebuffers_(1, &gfbo); gfbo = 0; }
    if(hmmshadowoffsettex) { glDeleteTextures(1, &hmmshadowoffsettex); hmmshadowoffsettex = 0; }
    if(gdepthtex) { glDeleteTextures(1, &gdepthtex); gdepthtex = 0; }
    if(gcolortex) { glDeleteTextures(1, &gcolortex); gcolortex = 0; }
    if(gnormaltex) { glDeleteTextures(1, &gnormaltex); gnormaltex = 0; }
    if(gglowtex) { glDeleteTextures(1, &gglowtex); gglowtex = 0; }
    if(gstencilrb) { glDeleteRenderbuffers_(1, &gstencilrb); gstencilrb = 0; }
    if(gdepthrb) { glDeleteRenderbuffers_(1, &gdepthrb); gdepthrb = 0; }
    if(hdrfbo) { glDeleteFramebuffers_(1, &hdrfbo); hdrfbo = 0; }
    if(hdrtex) { glDeleteTextures(1, &hdrtex); hdrtex = 0; }
    if(refractfbo) { glDeleteFramebuffers_(1, &refractfbo); refractfbo = 0; }
    if(refracttex) { glDeleteTextures(1, &refracttex); refracttex = 0; }
    gw = gh = -1;
    cleanupscale();
    cleanupmsbuffer();
    cleardeferredlightshaders();
}

VAR(msaadepthblit, 0, 0, 1);

void resolvemsaadepth(int w, int h)
{
    if(!msaasamples || msaalight) return;

    renderer::profiling::Timer resolvetimer("msaa depth resolve", renderer::profiling::GBUFFER, !drawtex);

    if(msaadepthblit)
    {
        glBindFramebuffer_(GL_READ_FRAMEBUFFER, msfbo);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, gfbo);
        if(ghasstencil) glClear(GL_STENCIL_BUFFER_BIT);
        glBlitFramebuffer_(0, 0, w, h, 0, 0, w, h, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    }
    if(!msaadepthblit || gdepthformat)
    {
        glBindFramebuffer_(GL_FRAMEBUFFER, gfbo);
        glViewport(0, 0, w, h);
        maskgbuffer("d");
        if(!msaadepthblit)
        {
            if(ghasstencil)
            {
                glStencilFunc(GL_ALWAYS, 0, ~0);
                glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
                glEnable(GL_STENCIL_TEST);
            }
            glDepthFunc(GL_ALWAYS);
            SETSHADER(msaaresolvedepth);
        }
        else
        {
             glDisable(GL_DEPTH_TEST);
             SETSHADER(msaaresolve);
        }
        glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
        screenquad();
        maskgbuffer("cnd");
        if(!msaadepthblit)
        {
            if(ghasstencil) glDisable(GL_STENCIL_TEST);
            glDepthFunc(GL_LESS);
        }
        else glEnable(GL_DEPTH_TEST);
    }

    resolvetimer.end();
}

void resolvemsaacolor(int w = vieww, int h = viewh)
{
    if(!msaalight) return;

    renderer::profiling::Timer resolvetimer("msaa resolve", renderer::profiling::POST_PROCESSING, !drawtex);

    glBindFramebuffer_(GL_READ_FRAMEBUFFER, mshdrfbo);
    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, hdrfbo);
    glBlitFramebuffer_(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);

    glBindFramebuffer_(GL_FRAMEBUFFER, hdrfbo);

    resolvetimer.end();
}

VARFP(hdrprec, 0, 2, 3, cleanupgbuffer());
FVARFP(hdrgamma, 1e-3f, 2, 1e3f, initwarning("HDR setup", INIT_LOAD, CHANGE_SHADERS));
VARFP(gscale, 25, 100, 100, cleanupgbuffer());
VARFP(gscalecubic, 0, 0, 1, cleanupgbuffer());
VARFP(gscalenearest, 0, 0, 1, cleanupgbuffer());
FVARFP(gscalecubicsoft, 0, 0, 1, initwarning("scaling setup", INIT_LOAD, CHANGE_SHADERS));

float ldrscale = 1.0f, ldrscaleb = 1.0f/255;

void copyhdr(int sw, int sh, GLuint fbo, int dw, int dh, bool flipx, bool flipy, bool swapxy)
{
    if(!dw) dw = sw;
    if(!dh) dh = sh;

    if(msaalight) resolvemsaacolor(sw, sh);
    GLERROR;

    glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, dw, dh);

    SETSHADER(reorient);
    vec reorientx(flipx ? -0.5f : 0.5f, 0, 0.5f), reorienty(0, flipy ? -0.5f : 0.5f, 0.5f);
    if(swapxy) swap(reorientx, reorienty);
    reorientx.mul(sw);
    reorienty.mul(sh);
    LOCALPARAM(reorientx, reorientx);
    LOCALPARAM(reorienty, reorienty);

    glBindTexture(GL_TEXTURE_RECTANGLE, hdrtex);
    screenquad();
    GLERROR;

    hdrclear = 3;
}

void loadhdrshaders(int aa)
{
    const char *shadername = "tonemap";
    switch(aa)
    {
        case AA_LUMA: shadername = "tonemapluma"; break;
        case AA_MASKED: shadername = "tonemapmasked"; break;
        case AA_SPLIT: shadername = "tonemapsplit"; break;
        case AA_SPLIT_LUMA: shadername = "tonemapsplitluma"; break;
        case AA_SPLIT_MASKED: shadername = "tonemapsplitmasked"; break;
    }
    useshaderbyname(shadername);
}

void processhdr(GLuint outfbo, int aa)
{
    if(msaalight) resolvemsaacolor();
    GLOBALPARAMF(hdrgamma, hdrgamma, 1.0f/hdrgamma);
    if(!renderer::processhdr(hdrtex, vieww, viewh, outfbo, aa)) fatal("HDR post-processing failed");
}

VAR(debugdepth, 0, 0, 1);

void viewdepth()
{
    int w = min(hudw, hudh)/2, h = (w*hudh)/hudw;
    if(!setdebugshader("hudrect")) return;
    gle::colorf(1, 1, 1);
    glBindTexture(GL_TEXTURE_RECTANGLE, gdepthtex);
    debugquad(0, 0, w, h, 0, 0, gw, gh);
}

VAR(debugstencil, 0, 0, 0xFF);

void viewstencil()
{
    if(!ghasstencil || !hdrfbo) return;
    glBindFramebuffer_(GL_FRAMEBUFFER, hdrfbo);
    glViewport(0, 0, gw, gh);

    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);

    glStencilFunc(GL_NOTEQUAL, 0, debugstencil);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glEnable(GL_STENCIL_TEST);
    SETSHADER(hudnotexture);
    gle::colorf(1, 1, 1);
    debugquad(0, 0, hudw, hudh, 0, 0, gw, gh);
    glDisable(GL_STENCIL_TEST);

    glBindFramebuffer_(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, hudw, hudh);

    int w = min(hudw, hudh)/2, h = (w*hudh)/hudw;
    if(!setdebugshader("hudrect")) return;
    gle::colorf(1, 1, 1);
    glBindTexture(GL_TEXTURE_RECTANGLE, hdrtex);
    debugquad(0, 0, w, h, 0, 0, gw, gh);
}

VAR(debugrefract, 0, 0, 1);

void viewrefract()
{
    int w = min(hudw, hudh)/2, h = (w*hudh)/hudw;
    if(!setdebugshader("hudrect")) return;
    gle::colorf(1, 1, 1);
    glBindTexture(GL_TEXTURE_RECTANGLE, refracttex);
    debugquad(0, 0, w, h, 0, 0, gw, gh);
}

VARF(avatarshadowstencil, 0, 1, 2, initwarning("g-buffer setup", INIT_LOAD, CHANGE_SHADERS));

int avatarmask = 0;

bool useavatarmask() { return avatarshadowstencil && ghasstencil && (!msaasamples || (msaalight && avatarshadowstencil > 1)); }

void enableavatarmask()
{
    if(useavatarmask())
    {
        avatarmask = 0x40;
        glStencilFunc(GL_ALWAYS, avatarmask, ~0);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        glEnable(GL_STENCIL_TEST);
    }
}

void disableavatarmask()
{
    if(avatarmask)
    {
        avatarmask = 0;
        glDisable(GL_STENCIL_TEST);
    }
}

void cleanupvolumetric()
{
    renderer::volumetrics::cleanup();
}

VARFP(volumetric, 0, 1, 1, cleanupvolumetric());
void rendervolumetric(bool specialfog)
{
    if(!volumetric) return;
    if(specialfog)
    {
        renderer::volumetrics::resethistory();
        return;
    }
    renderer::volumetrics::render();
}
FVAR(refractmargin, 0, 0.1f, 1);
FVAR(refractdepth, 1e-3f, 16, 1e3f);

VARFP(transparentmaterialslayers, 1, 4, 8, cleanupmateriallayers());
int transparentlayer = 0;

namespace
{
    GLuint materialpeelfbo = 0, materialpeelrb = 0, materialpeels[3] = { 0, 0, 0 };
    GLuint materialbackgroundfbo = 0, materialbackground = 0;
    int materialbufferw = 0, materialbufferh = 0;

    GLenum materialtarget()
    {
        return msaalight ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
    }

    void bindmaterialtexture(int unit, GLuint texture)
    {
        glActiveTexture_(GL_TEXTURE0 + unit);
        if(glBindSampler_) glBindSampler_(unit, 0);
        glBindTexture(materialtarget(), texture);
        glActiveTexture_(GL_TEXTURE0);
    }

    void allocmaterialtexture(GLuint &texture, GLenum format)
    {
        const GLenum target = materialtarget();
        glGenTextures(1, &texture);
        glBindTexture(target, texture);
        if(msaalight) glTexImage2DMultisample_(target, msaasamples, format, materialbufferw, materialbufferh, GL_TRUE);
        else createtexture(texture, materialbufferw, materialbufferh, NULL, 3, 0, format, target);
        glBindTexture(target, 0);
    }

    void setupmateriallayers(int layers)
    {
        if(materialbufferw != gw || materialbufferh != gh) cleanupmateriallayers();
        if(materialbackgroundfbo && (layers == 1 || materialpeels[layers - 2])) return;

        materialbufferw = gw;
        materialbufferh = gh;
        const GLenum depthformat = ghasstencil > 1 ? GL_DEPTH24_STENCIL8 : GL_DEPTH_COMPONENT24;
        const GLenum target = materialtarget();
        if(!materialbackgroundfbo)
        {
            static const GLenum formats[] = { GL_RGBA8, GL_R16F, GL_R32F };
            glGenFramebuffers_(1, &materialbackgroundfbo);
            glBindFramebuffer_(GL_FRAMEBUFFER, materialbackgroundfbo);
            allocmaterialtexture(materialbackground, gdepthformat ? formats[gdepthformat - 1] : depthformat);
            glFramebufferTexture2D_(GL_FRAMEBUFFER, gdepthformat ? GL_COLOR_ATTACHMENT0 : GL_DEPTH_ATTACHMENT, target, materialbackground, 0);
            if(!gdepthformat)
            {
                glDrawBuffer(GL_NONE);
                glReadBuffer(GL_NONE);
            }
            if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fatal("failed allocating material background depth!");
        }

        if(layers == 1) return;
        if(!materialpeelfbo)
        {
            glGenFramebuffers_(1, &materialpeelfbo);
            glGenRenderbuffers_(1, &materialpeelrb);
            glBindFramebuffer_(GL_FRAMEBUFFER, materialpeelfbo);
            glBindRenderbuffer_(GL_RENDERBUFFER, materialpeelrb);
            if(msaalight) glRenderbufferStorageMultisample_(GL_RENDERBUFFER, msaasamples, depthformat, materialbufferw, materialbufferh);
            else glRenderbufferStorage_(GL_RENDERBUFFER, depthformat, materialbufferw, materialbufferh);
            glBindRenderbuffer_(GL_RENDERBUFFER, 0);
            glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, materialpeelrb);
        }
        loopi(layers - 1) if(!materialpeels[i]) allocmaterialtexture(materialpeels[i], GL_RGBA8);

        glBindFramebuffer_(GL_FRAMEBUFFER, materialpeelfbo);
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, materialpeels[0], 0);
        if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fatal("failed allocating material peel buffer!");
    }

    void copymaterialbackground()
    {
        glBindFramebuffer_(GL_READ_FRAMEBUFFER, msaalight ? msfbo : gfbo);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, materialbackgroundfbo);
        if(gdepthformat) glReadBuffer(GL_COLOR_ATTACHMENT3);
        glBlitFramebuffer_(0, 0, vieww, viewh, 0, 0, vieww, viewh, gdepthformat ? GL_COLOR_BUFFER_BIT : GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        if(gdepthformat) glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    template<class Draw> void drawmaterialsamples(bool perSample, const Draw &draw)
    {
        if(!perSample || !msaalight || msaalight == 3)
        {
            draw();
            return;
        }

        // Without sample shading, select one sample per draw and evaluate the depth plane at its position.
        glEnable(GL_SAMPLE_MASK);
        loopi(msaasamples)
        {
            glSampleMaski_(0, 1u << i);
            GLOBALPARAMF(materialsample, float(i), msaapositions[i].x - 0.5f, msaapositions[i].y - 0.5f);
            draw();
        }
        glSampleMaski_(0, ~0u);
        glDisable(GL_SAMPLE_MASK);
        GLOBALPARAMF(materialsample, 0, 0, 0);
    }

    void peelmaterialdepths(int layers, int hasmats, Shader *shader)
    {
        glBindFramebuffer_(GL_READ_FRAMEBUFFER, msaalight ? msfbo : gfbo);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, materialpeelfbo);
        glDisable(GL_CULL_FACE);
        if(wireframe && editmode) glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);

        const int x1 = max(int(floor((matrefractsx1*0.5f + 0.5f)*vieww)), 0);
        const int y1 = max(int(floor((matrefractsy1*0.5f + 0.5f)*viewh)), 0);
        const int x2 = min(int(ceil((matrefractsx2*0.5f + 0.5f)*vieww)), vieww);
        const int y2 = min(int(ceil((matrefractsy2*0.5f + 0.5f)*viewh)), viewh);

        const bool dither = glIsEnabled(GL_DITHER);
        if(dither) glDisable(GL_DITHER);

        // Save the nearest remaining depth at each sample. Compositing a layer then uses the
        // next nearer peel as its lower bound and the live G-buffer depth as its upper bound.
        glEnable(GL_SCISSOR_TEST);
        glScissor(x1, y1, x2 - x1, y2 - y1);
        glClearColor(1, 1, 1, 1);
        loopi(layers - 1)
        {
            glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, materialtarget(), materialpeels[i], 0);
            // The cleared depth means no fragment survived at this pixel.
            glClear(GL_COLOR_BUFFER_BIT);
            glBlitFramebuffer_(x1, y1, x2, y2, x1, y1, x2, y2, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            bindmaterialtexture(10, i ? materialpeels[i - 1] : 0);
            GLOBALPARAMF(materialpeeling, i != 0 ? 1.0f : 0.0f);
            drawmaterialsamples(true, [&]
            {
                if(hasmats & VISIBLE_WATER)
                {
                    renderwater(false, false, shader);
                    renderwaterfalls(false, false, shader);
                }
                if(hasmats & VISIBLE_GLASS) renderglass(false, false, shader);
            });
        }
        glDisable(GL_SCISSOR_TEST);

        if(dither) glEnable(GL_DITHER);
        if(wireframe && editmode) glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        glEnable(GL_CULL_FACE);
    }
}

static void cleanupmateriallayers()
{
    if(materialpeelfbo) glDeleteFramebuffers_(1, &materialpeelfbo);
    if(materialpeelrb) glDeleteRenderbuffers_(1, &materialpeelrb);
    if(materialpeels[0]) glDeleteTextures(3, materialpeels);
    if(materialbackgroundfbo) glDeleteFramebuffers_(1, &materialbackgroundfbo);
    if(materialbackground) glDeleteTextures(1, &materialbackground);
    materialpeelfbo = materialpeelrb = materialbackgroundfbo = materialbackground = 0;
    materialpeels[0] = materialpeels[1] = materialpeels[2] = 0;
    materialbufferw = materialbufferh = 0;
}

namespace
{
    using namespace renderer::raytracing;

    GLuint receiverfbo, receiverdepth, receivercolor;
    int receiverwidth, receiverheight, receiversamples;
    GLenum receiverdepthformat;

    bool hasreflectionreceiver(ReflectionSurface surface)
    {
        loopk(4)
        {
            if(surface == REFLECTION_GLASS)
            {
                if(!glasssurfs[k].empty()) return true;
            }
            else
            {
                if(!waterfallsurfs[k].empty()) return true;
                const vector<materialsurface> &water = watersurfs[k];
                loopv(water) if(camera1->o.z >= water[i].o.z - WATER_OFFSET) return true;
            }
        }
        return false;
    }

    GLenum reflectionreceivertarget()
    {
        return msaasamples ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
    }

    bool setupreflectionreceiver()
    {
        const GLenum depthformat = ghasstencil > 1 ? GL_DEPTH24_STENCIL8 : GL_DEPTH_COMPONENT24;
        if(receiverwidth != vieww || receiverheight != viewh || receiversamples != msaasamples || receiverdepthformat != depthformat)
            cleanupreflectionreceivers();
        if(!receiverfbo)
        {
            glGenFramebuffers_(1, &receiverfbo);
            glGenRenderbuffers_(1, &receiverdepth);
            if(!receiverfbo || !receiverdepth)
            {
                cleanupreflectionreceivers();
                return false;
            }
            glBindFramebuffer_(GL_FRAMEBUFFER, receiverfbo);
            glBindRenderbuffer_(GL_RENDERBUFFER, receiverdepth);
            if(msaasamples) glRenderbufferStorageMultisample_(GL_RENDERBUFFER, msaasamples, depthformat, vieww, viewh);
            else glRenderbufferStorage_(GL_RENDERBUFFER, depthformat, vieww, viewh);
            glBindRenderbuffer_(GL_RENDERBUFFER, 0);
            glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, receiverdepth);
            glDrawBuffer(GL_COLOR_ATTACHMENT0);
            receiverwidth = vieww;
            receiverheight = viewh;
            receiversamples = msaasamples;
            receiverdepthformat = depthformat;
        }
        else glBindFramebuffer_(GL_FRAMEBUFFER, receiverfbo);

        const GLenum target = reflectionreceivertarget();
        glActiveTexture_(GL_TEXTURE0);
        if(!receivercolor)
        {
            glGenTextures(1, &receivercolor);
            if(!receivercolor) return false;
            glBindTexture(target, receivercolor);
            if(msaasamples) glTexImage2DMultisample_(target, msaasamples, GL_RG32UI, vieww, viewh, GL_TRUE);
            else
            {
                glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexImage2D(target, 0, GL_RG32UI, vieww, viewh, 0, GL_RG_INTEGER, GL_UNSIGNED_INT, NULL);
            }
            glBindTexture(target, 0);
        }
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, receivercolor, 0);
        if(glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) return true;
        cleanupreflectionreceivers();
        return false;
    }

    bool reflectionreceivershaders(ReflectionSurface surface)
    {
        static const char *const watershaders[] = { "waterrtcapture", "waterrt", "waterrtcaustics", "waterfallrtcapture", "waterfallrt" };
        static const char *const glassshaders[] = { "glassrtcapture", "glassrt" };
        const char *const *names = surface == REFLECTION_WATER ? watershaders : glassshaders;
        const int count = surface == REFLECTION_WATER ? sizeof(watershaders)/sizeof(watershaders[0]) : sizeof(glassshaders)/sizeof(glassshaders[0]);
        bool ready = true;
        loopi(count) if(!queuedeferredshader(names[i])) ready = false;
        return ready;
    }

    void tracetransparentreflections()
    {
        using namespace renderer::profiling;

        bool haveframebuffers = false, enabled = false;
        GLint previousdraw = 0, previousread = 0;
        for(int i = REFLECTION_WATER; i < REFLECTION_SURFACES; ++i)
        {
            const ReflectionSurface surface = ReflectionSurface(i);
            if(!transparentreflectionenabled(surface))
            {
                skiptransparentreflection(surface);
                continue;
            }
            enabled = true;
            if(!hasreflectionreceiver(surface))
            {
                skiptransparentreflection(surface);
                continue;
            }
            const bool receiversready = reflectionreceivershaders(surface);
            if(!preparereflections(surface) || !receiversready)
            {
                skiptransparentreflection(surface);
                continue;
            }
            if(!haveframebuffers)
            {
                glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousdraw);
                glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousread);
                haveframebuffers = true;
            }
            bool captured;
            {
                Scope total(RT_REFLECTION_ALL), preparation(RT_REFLECTION_RECEIVERS);
                captured = setupreflectionreceiver();
                if(captured)
                {
                    // Capture each material type against opaque depth so either can sit behind the other.
                    glBindFramebuffer_(GL_READ_FRAMEBUFFER, msaalight ? msfbo : gfbo);
                    glBlitFramebuffer_(0, 0, vieww, viewh, 0, 0, vieww, viewh, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
                    static const GLuint clearreceiver[4] = { 0, 0, 0, 0 };
                    glClearBufferuiv_(GL_COLOR, 0, clearreceiver);
                    glDisable(GL_CULL_FACE);
                    if(surface == REFLECTION_WATER)
                    {
                        renderwater(true);
                        renderwaterfalls(true);
                    }
                    else renderglass(true);
                    glEnable(GL_CULL_FACE);
                    glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, reflectionreceivertarget(), 0, 0);
                }
            }
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousdraw);
            glBindFramebuffer_(GL_READ_FRAMEBUFFER, previousread);
            if(!captured || !tracereflections(surface, receivercolor)) skiptransparentreflection(surface);
        }
        if(!enabled) cleanupreflectionreceivers();

        const int samples = max(1, receiversamples);
        unsigned long long bytes = receiverdepth ? 4ull * receiverwidth * receiverheight * samples : 0;
        if(receivercolor) bytes += 8ull * receiverwidth * receiverheight * samples;
        bytes += transparentreflectionbytes();
        if(bytes) record(track(RT_REFLECTION_RECEIVER_VRAM), RT_REFLECTION_RECEIVER_VRAM, double(bytes)/1024.0);
    }

    bool bindtransparentreflection(ReflectionSurface surface)
    {
        const GLuint reflection = reflectiontexture(surface);
        if(!reflection) return false;
        glActiveTexture_(GL_TEXTURE5);
        glBindSampler_(5, 0);
        glBindTexture(GL_TEXTURE_2D, reflection);
        glActiveTexture_(GL_TEXTURE6);
        glBindSampler_(6, 0);
        glBindTexture(GL_TEXTURE_2D, reflectionmetadata(surface));
        glActiveTexture_(GL_TEXTURE0);

        const vec2 sample = msaasamples && !msaapositions.empty() ? msaapositions[0] : vec2(0.5f, 0.5f);
        GLOBALPARAM(rtReceiverSample, sample);
        if(reflectionreceiverupscaled(surface)) bindreflectionreceiverparams();
        return true;
    }
}

static void cleanupreflectionreceivers()
{
    if(receivercolor) glDeleteTextures(1, &receivercolor);
    if(receiverdepth) glDeleteRenderbuffers_(1, &receiverdepth);
    if(receiverfbo) glDeleteFramebuffers_(1, &receiverfbo);
    receivercolor = receiverdepth = receiverfbo = 0;
    receiverwidth = receiverheight = receiversamples = 0;
    receiverdepthformat = 0;
}

void rendertransparent()
{
    int hasalphavas = findalphavas();
    int hasmats = findmaterials();
    bool hasmodels = transmdlsx1 < transmdlsx2 && transmdlsy1 < transmdlsy2;
    if(!drawtex) tracetransparentreflections();
    if(!hasalphavas && !hasmats && !hasmodels)
    {
        if(!editmode) renderparticles();
        return;
    }

    if(!editmode && particlelayers && ghasstencil) renderparticles(PL_UNDER);

    renderer::profiling::Timer transtimer("transparent", renderer::profiling::TRANSPARENCY);

    const int refractive = hasmats & (VISIBLE_WATER | VISIBLE_GLASS);
    GLOBALPARAMF(refractdepth, 1.0f/refractdepth);
    if((hasalphavas&4) || (debugrefract && refractive))
    {
        glBindFramebuffer_(GL_FRAMEBUFFER, msaalight ? msrefractfbo : refractfbo);
        glDepthMask(GL_FALSE);
        if(msaalight) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
        else glBindTexture(GL_TEXTURE_RECTANGLE, gdepthtex);
        float sx1 = min(alpharefractsx1, matrefractsx1), sy1 = min(alpharefractsy1, matrefractsy1),
              sx2 = max(alpharefractsx2, matrefractsx2), sy2 = max(alpharefractsy2, matrefractsy2);
        bool scissor = sx1 > -1 || sy1 > -1 || sx2 < 1 || sy2 < 1;
        if(scissor)
        {
            int x1 = int(floor(max(sx1*0.5f+0.5f-refractmargin*viewh/vieww, 0.0f)*vieww)),
                y1 = int(floor(max(sy1*0.5f+0.5f-refractmargin, 0.0f)*viewh)),
                x2 = int(ceil(min(sx2*0.5f+0.5f+refractmargin*viewh/vieww, 1.0f)*vieww)),
                y2 = int(ceil(min(sy2*0.5f+0.5f+refractmargin, 1.0f)*viewh));
            glEnable(GL_SCISSOR_TEST);
            glScissor(x1, y1, x2 - x1, y2 - y1);
        }
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        if(scissor) glDisable(GL_SCISSOR_TEST);
        if(hasalphavas&4)
        {
            SETSHADER(hmmrefractmask);
            renderrefractmask();
        }
        if(refractive)
        {
            SETSHADER(refractmask);
            rendermaterialmask();
        }

        glDepthMask(GL_TRUE);
    }

    int materiallayers = refractive ? transparentmaterialslayers : 0;
    Shader *peelshader = materiallayers > 1 ? useshaderbyname("materialpeel") : NULL;
    if(materiallayers > 1 && (!peelshader || !peelshader->loaded())) materiallayers = 1;
    if(materiallayers) setupmateriallayers(materiallayers);

    matrix4 raymatrix(vec(-0.5f*vieww*projmatrix.a.x, 0, 0.5f*vieww - 0.5f*vieww*projmatrix.c.x),
                      vec(0, -0.5f*viewh*projmatrix.b.y, 0.5f*viewh - 0.5f*viewh*projmatrix.c.y));
    raymatrix.muld(cammatrix);
    GLOBALPARAM(raymatrix, raymatrix);
    GLOBALPARAM(linearworldmatrix, linearworldmatrix);

    uint tiles[LIGHTTILE_MAXH];
    float allsx1 = 1, allsy1 = 1, allsx2 = -1, allsy2 = -1, sx1, sy1, sx2, sy2;

    enum { LAVA, ALPHA_BACK, MATERIAL, ALPHA_FRONT, MODELS };
    // Preserve the existing stencil IDs for alpha geometry, lava and models. Bit 3 stays reserved for MSAA edges.
    static const int materialstencils[] = { 5, 6, 7, 0x15 };
    if(ghasstencil) glEnable(GL_STENCIL_TEST);

    for(int pass = LAVA, rank = materiallayers - 1; pass <= MODELS; )
    {
        const int layer = pass;
        const int materialrank = layer == MATERIAL ? rank-- : -1;
        if(layer != MATERIAL || rank < 0) ++pass;
        int stencil;
        switch(layer)
        {
        case LAVA:
            if(!(hasmats & VISIBLE_LAVA)) continue;
            stencil = 1;
            sx1 = matliquidsx1; sy1 = matliquidsy1; sx2 = matliquidsx2; sy2 = matliquidsy2;
            memcpy(tiles, matliquidtiles, sizeof(tiles));
            break;
        case ALPHA_BACK:
            if(!(hasalphavas&1)) continue;
            stencil = 2;
            sx1 = alphabacksx1; sy1 = alphabacksy1; sx2 = alphabacksx2; sy2 = alphabacksy2;
            memcpy(tiles, alphatiles, sizeof(tiles));
            break;
        case MATERIAL:
            if(materialrank < 0) continue;
            if(materiallayers > 1 && materialrank == materiallayers - 1)
            {
                if(ghasstencil) glDisable(GL_STENCIL_TEST);
                peelmaterialdepths(materiallayers, hasmats, peelshader);
                if(ghasstencil) glEnable(GL_STENCIL_TEST);
            }
            copymaterialbackground();
            stencil = materialstencils[materialrank];
            sx1 = matrefractsx1; sy1 = matrefractsy1; sx2 = matrefractsx2; sy2 = matrefractsy2;
            loopj(LIGHTTILE_MAXH) tiles[j] = matliquidtiles[j] | matsolidtiles[j];
            break;
        case ALPHA_FRONT:
            if(!(hasalphavas&2)) continue;
            stencil = 3;
            sx1 = alphafrontsx1; sy1 = alphafrontsy1; sx2 = alphafrontsx2; sy2 = alphafrontsy2;
            memcpy(tiles, alphatiles, sizeof(tiles));
            break;
        case MODELS:
            if(!hasmodels) continue;
            stencil = 4;
            sx1 = transmdlsx1; sy1 = transmdlsy1; sx2 = transmdlsx2; sy2 = transmdlsy2;
            memcpy(tiles, transmdltiles, sizeof(tiles));
            break;

        default:
            continue;
        }

        transparentlayer = stencil;
        GLOBALPARAMF(transparentmodel, layer == MODELS ? 1.0f : 0.0f);

        allsx1 = min(allsx1, sx1);
        allsy1 = min(allsy1, sy1);
        allsx2 = max(allsx2, sx2);
        allsy2 = max(allsy2, sy2);

        glBindFramebuffer_(GL_FRAMEBUFFER, msaalight ? msfbo : gfbo);
        if(ghasstencil)
        {
            glStencilFunc(GL_ALWAYS, stencil, ~0);
            glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        }
        else
        {
            bool scissor = sx1 > -1 || sy1 > -1 || sx2 < 1 || sy2 < 1;
            if(scissor)
            {
                int x1 = int(floor((sx1*0.5f+0.5f)*vieww)), y1 = int(floor((sy1*0.5f+0.5f)*viewh)),
                    x2 = int(ceil((sx2*0.5f+0.5f)*vieww)), y2 = int(ceil((sy2*0.5f+0.5f)*viewh));
                glEnable(GL_SCISSOR_TEST);
                glScissor(x1, y1, x2 - x1, y2 - y1);
            }

            maskgbuffer("n");
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            if(scissor) glDisable(GL_SCISSOR_TEST);
        }
        preparehmmshadowoffset(msaalight != 0, true);
        maskgbuffer("cndgs");

        if(wireframe && editmode) glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);

        const bool stains = layer == ALPHA_FRONT ||
                            (layer == MATERIAL && (hasmats & VISIBLE_GLASS) && (ghasstencil || materialrank == 0));
        switch(layer)
        {
        case LAVA:
            glDisable(GL_CULL_FACE);
            renderlava();
            glEnable(GL_CULL_FACE);
            break;
        case ALPHA_BACK:
        case ALPHA_FRONT:
            bindmaterialtexture(7, msaalight ? msrefracttex : refracttex);
            bindmaterialtexture(8, msaalight ? mshdrtex : hdrtex);
            bindmaterialtexture(9, msaalight ? msdepthtex : gdepthtex);
            renderalphageom(layer == ALPHA_BACK ? 1 : 2);
            break;
        case MATERIAL:
        {
            bindmaterialtexture(7, materialbackground);
            bindmaterialtexture(8, msaalight ? mshdrtex : hdrtex);
            bindmaterialtexture(10, materialrank ? materialpeels[materialrank - 1] : 0);
            GLOBALPARAMF(materialpeeling, materialrank ? 1.0f : 0.0f);
            glDisable(GL_CULL_FACE);
            if(materialrank)
            {
                const int x1 = max(int(floor((sx1*0.5f + 0.5f)*vieww)), 0), y1 = max(int(floor((sy1*0.5f + 0.5f)*viewh)), 0);
                const int x2 = min(int(ceil((sx2*0.5f + 0.5f)*vieww)), vieww), y2 = min(int(ceil((sy2*0.5f + 0.5f)*viewh)), viewh);
                glEnable(GL_SCISSOR_TEST);
                glScissor(x1, y1, x2 - x1, y2 - y1);
            }
            drawmaterialsamples(materiallayers > 1, [&]
            {
                if(hasmats & VISIBLE_WATER)
                {
                    const bool hybrid = !drawtex && bindtransparentreflection(renderer::raytracing::REFLECTION_WATER);
                    renderwater(false, hybrid);
                    renderwaterfalls(false, hybrid);
                }
                if(hasmats & VISIBLE_GLASS)
                {
                    const bool hybrid = !drawtex && bindtransparentreflection(renderer::raytracing::REFLECTION_GLASS);
                    renderglass(false, hybrid);
                }
            });
            if(materialrank) glDisable(GL_SCISSOR_TEST);
            glEnable(GL_CULL_FACE);
            break;
        }
        case MODELS:
            rendertransparentmodelbatches(stencil);
            break;
        }

        if(stains) renderstains(STAINBUF_TRANSPARENT, true, stencil);

        if(wireframe && editmode) glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

        GLuint modelprobes = 0;
        if(layer == MODELS && !drawtex && !(editmode && fullbright) && renderer::lighting::probes::active())
        {
            const renderer::lighting::OpaqueInputs inputs = { msaalight ? mscolortex : gcolortex, msaalight ? msnormaltex : gnormaltex,
                                                              msaalight ? msdepthtex : gdepthtex, deferredshadowoffset(msaalight != 0, true),
                                                              false, false };
            modelprobes = renderer::lighting::probes::rendersignal(inputs, msaalight ? msaasamples : 0, false, 0);
        }

        if(msaalight)
        {
            glBindFramebuffer_(GL_FRAMEBUFFER, mshdrfbo);
            if((ghasstencil && msaaedgedetect) || msaalight==2) loopi(2) renderlights(sx1, sy1, sx2, sy2, tiles, stencil, i+1, true, modelprobes);
            else renderlights(sx1, sy1, sx2, sy2, tiles, stencil, 3, true, modelprobes);
        }
        else
        {
            glBindFramebuffer_(GL_FRAMEBUFFER, hdrfbo);
            renderlights(sx1, sy1, sx2, sy2, tiles, stencil, 0, true, modelprobes);
        }

        if(stains) renderstains(STAINBUF_TRANSPARENT, false, stencil);
    }

    transparentlayer = 0;

    if(ghasstencil) glDisable(GL_STENCIL_TEST);

    transtimer.end();

    if(editmode) return;

    if(particlelayers && ghasstencil)
    {
        bool scissor = allsx1 > -1 || allsy1 > -1 || allsx2 < 1 || allsy2 < 1;
        if(scissor)
        {
            int x1 = int(floor((allsx1*0.5f+0.5f)*vieww)), y1 = int(floor((allsy1*0.5f+0.5f)*viewh)),
                x2 = int(ceil((allsx2*0.5f+0.5f)*vieww)), y2 = int(ceil((allsy2*0.5f+0.5f)*viewh));
            glEnable(GL_SCISSOR_TEST);
            glScissor(x1, y1, x2 - x1, y2 - y1);
        }
        glStencilFunc(GL_NOTEQUAL, 0, 0x07);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glEnable(GL_STENCIL_TEST);
        renderparticles(PL_OVER);
        glDisable(GL_STENCIL_TEST);
        if(scissor) glDisable(GL_SCISSOR_TEST);

        renderparticles(PL_NOLAYER);
    }
    else renderparticles();
}

VAR(gdepthclear, 0, 1, 1);
VAR(gcolorclear, 0, 1, 1);

void preparegbuffer(bool depthclear)
{
    bool multisampled = msaasamples && (msaalight || !drawtex);
    const bool clearreflectioninputs = !drawtex && renderer::raytracing::reflectionspending();
    glBindFramebuffer_(GL_FRAMEBUFFER, multisampled ? msfbo : gfbo);
    glViewport(0, 0, vieww, viewh);

    if(drawtex && gdepthinit)
    {
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, vieww, viewh);
    }
    if(gdepthformat && (gdepthclear || clearreflectioninputs))
    {
        maskgbuffer("d");
        if(gdepthformat == 1) glClearColor(1, 1, 1, 1);
        else glClearColor(-farplane, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        maskgbuffer("cn");
    }
    else maskgbuffer("cnd");
    const bool clearcolor = gcolorclear || clearreflectioninputs || renderer::lighting::physical();
    if(clearcolor) glClearColor(0, 0, 0, 0);
    const bool clearstencil = depthclear && ghasstencil && (!msaasamples || msaalight || ghasstencil > 1);
    glClear((depthclear ? GL_DEPTH_BUFFER_BIT : 0) | (clearcolor ? GL_COLOR_BUFFER_BIT : 0) | (clearstencil ? GL_STENCIL_BUFFER_BIT : 0));
    preparehmmshadowoffset(multisampled, depthclear);
    maskgbuffer("cnds");
    if(drawtex && gdepthinit) glDisable(GL_SCISSOR_TEST);
    gdepthinit = true;

    matrix4 invscreenmatrix;
    invscreenmatrix.identity();
    invscreenmatrix.settranslation(-1.0f, -1.0f, -1.0f);
    invscreenmatrix.setscale(2.0f/vieww, 2.0f/viewh, 2.0f);
    eyematrix.muld(invprojmatrix, invscreenmatrix);
    if(drawtex == DRAWTEX_MINIMAP)
    {
        linearworldmatrix.muld(invcamprojmatrix, invscreenmatrix);
        if(!gdepthformat) worldmatrix = linearworldmatrix;
        linearworldmatrix.a.z = invcammatrix.a.z;
        linearworldmatrix.b.z = invcammatrix.b.z;
        linearworldmatrix.c.z = invcammatrix.c.z;
        linearworldmatrix.d.z = invcammatrix.d.z;
        if(gdepthformat) worldmatrix = linearworldmatrix;

        curradialfog = vec4(0, 0, 0, 0);
    }
    else
    {
        float xscale = eyematrix.a.x, yscale = eyematrix.b.y, xoffset = eyematrix.d.x, yoffset = eyematrix.d.y, zscale = eyematrix.d.z;
        matrix4 depthmatrix(vec(xscale/zscale, 0, xoffset/zscale), vec(0, yscale/zscale, yoffset/zscale));
        linearworldmatrix.muld(invcammatrix, depthmatrix);
        if(gdepthformat) worldmatrix = linearworldmatrix;
        else worldmatrix.muld(invcamprojmatrix, invscreenmatrix);

        curradialfog = vec4(xscale/zscale, yscale/zscale, xoffset/zscale, yoffset/zscale);
    }

    screenmatrix.identity();
    screenmatrix.settranslation(0.5f*vieww, 0.5f*viewh, 0.5f);
    screenmatrix.setscale(0.5f*vieww, 0.5f*viewh, 0.5f);
    screenmatrix.muld(camprojmatrix);

    if(renderer::lighting::physical()) renderer::lighting::capturetemporalview();

    GLOBALPARAMF(viewsize, vieww, viewh, 1.0f/vieww, 1.0f/viewh);
    GLOBALPARAM(radialfogscale, curradialfog);
    GLOBALPARAMF(gdepthscale, eyematrix.d.z, eyematrix.c.w, eyematrix.d.w);
    GLOBALPARAMF(gdepthinvscale, eyematrix.d.z / eyematrix.c.w, eyematrix.d.w / eyematrix.c.w);
    GLOBALPARAMF(gdepthpackparams, -1.0f/farplane, -255.0f/farplane, -(255.0f*255.0f)/farplane);
    GLOBALPARAMF(gdepthunpackparams, -farplane, -farplane/255.0f, -farplane/(255.0f*255.0f));
    GLOBALPARAM(worldmatrix, worldmatrix);

    GLOBALPARAMF(ldrscale, ldrscale);
    GLOBALPARAMF(hdrgamma, hdrgamma, 1.0f/hdrgamma);
    GLOBALPARAM(camera, camera1->o);
    float hmmdrawdistance = max(hmmdistance, 0.0f), hmmblend = min(max(hmmfadedistance, 0.0f), hmmdrawdistance);
    GLOBALPARAMF(hmmfade, hmmdrawdistance, hmmblend > 0.0f ? 1.0f/hmmblend : 0.0f);
    GLOBALPARAMF(hmmscale, hmmglobalscale);
    GLOBALPARAMF(millis, lastmillis/1000.0f);

    GLERROR;

    if(depthclear) resetlights();

    resetmodelbatches();
}

void rendergbuffer(bool depthclear)
{
    const bool reflections = !drawtex && renderer::raytracing::preparereflections();
    GLOBALPARAMF(rtReflectionActive, reflections ? 1.0f : 0.0f);

    renderer::hmm::profiletimer profiletimer(renderer::hmm::PROFILE_GBUFFER);
    timer *gcputimer = drawtex ? NULL : begintimer("g-buffer", false);
    const bool shared = renderer::profiling::recordingframe && profiletimer.share(renderer::profiling::GBUFFER, "g-buffer");
    renderer::profiling::Timer gtimer("g-buffer", renderer::profiling::GBUFFER, !drawtex, shared);

    preparegbuffer(depthclear);

    if(limitsky())
    {
        renderexplicitsky();
        GLERROR;
    }
    rendergeom();
    GLERROR;
    renderdecals();
    GLERROR;
    maskgbuffer("cnds");
    rendermapmodels();
    GLERROR;

    if(drawtex == DRAWTEX_MINIMAP)
    {
        if(depthclear) findmaterials();
        renderminimapmaterials();
        GLERROR;
    }
    else if(!drawtex)
    {
        rendermodelbatches();
        GLERROR;
        renderstains(STAINBUF_OPAQUE, true);
        renderstains(STAINBUF_MAPMODEL, true);
        GLERROR;
        //renderavatar();
        //GLERROR;
    }
    maskgbuffer("cnds");

    gtimer.end();
    endtimer(gcputimer);
}

void renderer::setupframe()
{
    GLERROR;
    setupgbuffer();
    if(!renderer::lighting::raytracedlighting) renderer::skylight::setup();
    if(ao && (aow < 0 || aoh < 0)) setupao(gw, gh);
    setupshadowresources();
    preparedeferredlightshaders();
    setupaa(gw, gh);
    GLERROR;
}

bool renderer::debugview()
{
    if(renderer::raytracing::reflectiondebugview() || renderer::raytracing::debugview()) return true;
    if(renderer::cortao::debugenabled()) viewao();
    else if(debugshadowatlas) viewshadowatlas();
    else if(debugao) viewao();
    else if(debugdepth) viewdepth();
    else if(debugstencil) viewstencil();
    else if(debugrefract) viewrefract();
    else if(debuglightscissor) viewlightscissor();
    else if(debugrsm) viewrsm();
    else if(debugrh) viewrh();
    else if(volumetricClouds::debugview()) {}
    else if(!debugaa()) return false;
    return true;
}

void renderer::cleanupframe()
{
    cleanupgbuffer();
    raytracing::cleanupdebug();
    renderer::skylight::cleanup();
    cleanupao();
    cleanupshadowatlas();
    cleanupradiancehints();
    lightsphere::cleanup();
    lensFlares::cleanup();
    cleanupaa();
}
