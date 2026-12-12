#include "deferred.h"
#include "lighttypes.h"
#include "lightprofile.h"
#include "../../engine/lightshadows.h"
#include "../profiler.h"
#include "../cortao.h"
#include "../particles/particles.h"
#include "../raytracing/raytracing.h"
#include "../renderer.h"
#include "../skylight.h"
#include "../volumetrics.h"

extern float avatarshadowdist;

VARP(localshapes, 0, 1, 1);
VARP(localattenuation, 0, 1, 1);
VARP(localpcss, 0, 1, 1);
VARP(localpcssadaptive, 0, 1, 1);
VARP(localpcssquality, 0, 1, 2);
VARP(localpcssblockers, 1, 6, 32);
VARP(localpcsssamples, 1, 6, 64);
FVARP(localpcssmaxpenumbra, 0, 16, 128);
FVARP(localpcssdist, 0, 128, 16384);
FVARP(localpcssminpixels, 0, 24, 1024);
VARP(localsoftshadow, 0, 1, 1);
FVARP(localsoftshadowsoftness, 0, 1, 64);
FVARP(localsoftshadowmaxradius, 0, 16, 256);
VARP(localsoftshadowsamples, 1, 4, 8);
FVARP(localsoftshadowdist, 0, 256, 16384);
FVARP(localsoftshadowminpixels, 0, 12, 1024);

static bool uselocalpcss()
{
    return localshapes && localpcss && glGenSamplers_ && glDeleteSamplers_ && glBindSampler_ && glSamplerParameteri_;
}

VAR(lightpassesused, 1, 0, 0);
VAR(lightparamcalculations, 1, 0, 0);
VAR(lightparamreuses, 1, 0, 0);
VAR(forcespotlights, 1, 0, 0);

static Shader *deferredlightshader = NULL, *deferredminimapshader = NULL, *deferredmsaapixelshader = NULL, *deferredmsaasampleshader = NULL;

void cleardeferredlightshaders()
{
    deferredlightshader = NULL;
    deferredminimapshader = NULL;
    deferredmsaapixelshader = NULL;
    deferredmsaasampleshader = NULL;
}

Shader *loaddeferredlightshader(const char *type = NULL)
{
    string common, shadow, sun;
    int commonlen = 0, shadowlen = 0, sunlen = 0;

    bool minimap = false, multisample = false, avatar = true;
    if(type)
    {
        if(strchr(type, 'm')) minimap = true;
        if(strchr(type, 'M')) multisample = true;
        if(strchr(type, 'D')) avatar = false;
        copystring(common, type);
        commonlen = strlen(common);
    }
    if(!minimap)
    {
        if(!multisample || msaalight) common[commonlen++] = 't';
        if(renderer::raytracing::reflectionsupported()) common[commonlen++] = 'j';
        if(avatar && useavatarmask()) common[commonlen++] = 'd';
        if(lighttilebatch)
        {
            common[commonlen++] = 'n';
            common[commonlen++] = '0' + lighttilebatch;
        }
    }
    if(usegatherforsm()) common[commonlen++] = smfilter > 2 ? 'G' : 'g';
    else if(smfilter) common[commonlen++] = smfilter > 2 ? 'E' : (smfilter > 1 ? 'F' : 'f');
    else common[commonlen++] = 'N';
    if(spotlights || forcespotlights) common[commonlen++] = 's';
    if(nospeclights) common[commonlen++] = 'z';
    common[commonlen] = '\0';

    shadow[shadowlen++] = 'p';
    if(smalpha > 1 && alphashadow > (smalphalights ? 0 : 1)) shadow[shadowlen++] = 'P';
    shadow[shadowlen] = '\0';

    int usecsm = 0, userh = 0;
    if(!getdirectionallightcolor().iszero() && csmshadowmap)
    {
        usecsm = csmsplits;
        sun[sunlen++] = 'c';
        if(usecsmpcss() && !minimap)
        {
            sun[sunlen++] = 'h';
            sun[sunlen++] = '0' + csmpcssquality;
        }
        if(smalpha && alphashadow) sun[sunlen++] = 'C';
        sun[sunlen++] = '0' + csmsplits;
        if(!minimap)
        {
            if(avatar && ao && aosun) sun[sunlen++] = 'A';
            if(gi && giscale && gidist)
            {
                userh = rhsplits;
                sun[sunlen++] = 'r';
                sun[sunlen++] = '0' + rhsplits;
            }
        }
    }
    if(!minimap)
    {
        if(avatar && ao) sun[sunlen++] = 'a';
        if(lighttilebatch && (!usecsm || batchsunlight > (userh ? 1 : 0))) sun[sunlen++] = 'b';
    }
    sun[sunlen] = '\0';

    defformatstring(name, "deferredlight%s%s%s", common, shadow, sun);
    return generateshader(name, "deferredlightshader \"%s\" \"%s\" \"%s\" %d %d %d", common, shadow, sun, usecsm, userh,
                          !minimap ? lighttilebatch : 0);
}

void loaddeferredlightshaders()
{
    if(msaasamples)
    {
        string opts;
        if(msaalight > 2) copystring(opts, "MS");
        else if(msaalight==2) copystring(opts, ghasstencil || !msaaedgedetect ? "MO" : "MOT");
        else formatstring(opts, ghasstencil || !msaaedgedetect ? "MR%d" : "MRT%d", msaasamples);
        deferredmsaasampleshader = loaddeferredlightshader(opts);
        deferredmsaapixelshader = loaddeferredlightshader("M");
        deferredlightshader = msaalight ? deferredmsaapixelshader : loaddeferredlightshader("D");
    }
    else deferredlightshader = loaddeferredlightshader();
}

namespace lightsphere
{
    vec *verts = NULL;
    GLushort *indices = NULL;
    int numverts = 0, numindices = 0;
    GLuint vbuf = 0, ebuf = 0;

    void init(int slices, int stacks)
    {
        numverts = (stacks+1)*(slices+1);
        verts = new vec[numverts];
        float ds = 1.0f/slices, dt = 1.0f/stacks, t = 1.0f;
        loopi(stacks+1)
        {
            float rho = M_PI*(1-t), s = 0.0f, sinrho = i && i < stacks ? sin(rho) : 0, cosrho = !i ? 1 : (i < stacks ? cos(rho) : -1);
            loopj(slices+1)
            {
                float theta = j==slices ? 0 : 2*M_PI*s;
                verts[i*(slices+1) + j] = vec(-sin(theta)*sinrho, -cos(theta)*sinrho, cosrho);
                s += ds;
            }
            t -= dt;
        }

        numindices = (stacks-1)*slices*3*2;
        indices = new ushort[numindices];
        GLushort *curindex = indices;
        loopi(stacks)
        {
            loopk(slices)
            {
                int j = i%2 ? slices-k-1 : k;
                if(i)
                {
                    *curindex++ = i*(slices+1)+j;
                    *curindex++ = i*(slices+1)+j+1;
                    *curindex++ = (i+1)*(slices+1)+j;
                }
                if(i+1 < stacks)
                {
                    *curindex++ = i*(slices+1)+j+1;
                    *curindex++ = (i+1)*(slices+1)+j+1;
                    *curindex++ = (i+1)*(slices+1)+j;
                }
            }
        }

        if(!vbuf) glGenBuffers_(1, &vbuf);
        gle::bindvbo(vbuf);
        glBufferData_(GL_ARRAY_BUFFER, numverts*sizeof(vec), verts, GL_STATIC_DRAW);
        DELETEA(verts);

        if(!ebuf) glGenBuffers_(1, &ebuf);
        gle::bindebo(ebuf);
        glBufferData_(GL_ELEMENT_ARRAY_BUFFER, numindices*sizeof(GLushort), indices, GL_STATIC_DRAW);
        DELETEA(indices);
    }

    void cleanup()
    {
        if(vbuf) { glDeleteBuffers_(1, &vbuf); vbuf = 0; }
        if(ebuf) { glDeleteBuffers_(1, &ebuf); ebuf = 0; }
    }

    void enable()
    {
        if(!vbuf) init(8, 4);
        gle::bindvbo(vbuf);
        gle::bindebo(ebuf);
        gle::vertexpointer(sizeof(vec), verts);
        gle::enablevertex();
    }

    void draw()
    {
        glDrawRangeElements_(GL_TRIANGLES, 0, numverts-1, numindices, GL_UNSIGNED_SHORT, indices);
        xtraverts += numindices;
        glde++;
    }

    void disable()
    {
        gle::disablevertex();
        gle::clearvbo();
        gle::clearebo();
    }
}

VAR(depthtestlights, 0, 2, 2);
FVAR(depthtestlightsclamp, 0, 0.999995f, 1);
VAR(depthfaillights, 0, 1, 1);
FVAR(lightradiustweak, 1, 1.11f, 2);

static inline void lightquad(float z = -1, float sx1 = -1, float sy1 = -1, float sx2 = 1, float sy2 = 1)
{
    gle::begin(GL_TRIANGLE_STRIP);
    gle::attribf(sx2, sy1, z);
    gle::attribf(sx1, sy1, z);
    gle::attribf(sx2, sy2, z);
    gle::attribf(sx1, sy2, z);
    gle::end();
}

static inline void lightquads(float z, float sx1, float sy1, float sx2, float sy2)
{
    gle::attribf(sx1, sy2, z);
    gle::attribf(sx2, sy2, z);
    gle::attribf(sx2, sy1, z);
    gle::attribf(sx1, sy1, z);
}

static inline void lightquads(float z, float sx1, float sy1, float sx2, float sy2, int tx1, int ty1, int tx2, int ty2)
{
    int vx1 = max(int(floor((sx1*0.5f+0.5f)*vieww)), ((tx1*lighttilevieww)/lighttilew)*lighttilealignw),
        vy1 = max(int(floor((sy1*0.5f+0.5f)*viewh)), ((ty1*lighttileviewh)/lighttileh)*lighttilealignh),
        vx2 = min(int(ceil((sx2*0.5f+0.5f)*vieww)), min(((tx2*lighttilevieww)/lighttilew)*lighttilealignw, vieww)),
        vy2 = min(int(ceil((sy2*0.5f+0.5f)*viewh)), min(((ty2*lighttileviewh)/lighttileh)*lighttilealignh, viewh));
    lightquads(z, (vx1*2.0f)/vieww-1.0f, (vy1*2.0f)/viewh-1.0f, (vx2*2.0f)/vieww-1.0f, (vy2*2.0f)/viewh-1.0f);
}

static inline void lightquads(float z, float sx1, float sy1, float sx2, float sy2, int x1, int y1, int x2, int y2, const uint *tilemask)
{
    if(!tilemask) lightquads(z, sx1, sy1, sx2, sy2, x1, y1, x2, y2);
    else for(int y = y1; y < y2;)
    {
        int starty = y;
        uint xmask = (1<<x2) - (1<<x1), startmask = tilemask[y] & xmask;
        do ++y; while(y < y2 && (tilemask[y]&xmask) == startmask);
        for(int x = x1; x < x2;)
        {
            while(x < x2 && !(startmask&(1<<x))) ++x;
            if(x >= x2) break;
            int startx = x;
            do ++x; while(x < x2 && startmask&(1<<x));
            lightquads(z, sx1, sy1, sx2, sy2, startx, starty, x, y);
        }
    }
}

static void lightquad(float sz1, float bsx1, float bsy1, float bsx2, float bsy2, const uint *tilemask)
{
    int btx1, bty1, btx2, bty2;
    calctilebounds(bsx1, bsy1, bsx2, bsy2, btx1, bty1, btx2, bty2);

    gle::begin(GL_QUADS);
    lightquads(sz1, bsx1, bsy1, bsx2, bsy2, btx1, bty1, btx2, bty2, tilemask);
    gle::end();
}

static void bindlighttexs(int msaapass = 0, bool transparent = false)
{
    if(msaapass) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mscolortex);
    else glBindTexture(GL_TEXTURE_RECTANGLE, gcolortex);
    glActiveTexture_(GL_TEXTURE1);
    if(msaapass) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msnormaltex);
    else glBindTexture(GL_TEXTURE_RECTANGLE, gnormaltex);
    if(transparent)
    {
        glActiveTexture_(GL_TEXTURE2);
        if(msaapass) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msglowtex);
        else glBindTexture(GL_TEXTURE_RECTANGLE, gglowtex);
    }
    glActiveTexture_(GL_TEXTURE3);
    if(msaapass) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
    else glBindTexture(GL_TEXTURE_RECTANGLE, gdepthtex);
    GLuint shadowoffset = deferredshadowoffset(msaapass != 0, false);
    GLOBALPARAMF(hmmshadowoffsetactive, shadowoffset ? 1.0f : 0.0f);
    if(shadowoffset)
    {
        glActiveTexture_(GL_TEXTURE16);
        glBindTexture(msaapass ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE, shadowoffset);
    }
    glActiveTexture_(GL_TEXTURE4);
    glBindTexture(shadowatlastarget, shadowatlastex);
    if(usesmcomparemode()) setsmcomparemode(); else setsmnoncomparemode();
    if(ao)
    {
        glActiveTexture_(GL_TEXTURE5);
        glBindTexture(GL_TEXTURE_RECTANGLE, cortaoactive ? renderer::cortao::outputtexture() : (aotex[2] ? aotex[2] : aotex[0]));
    }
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
    renderer::skylight::binddeferred(renderedcsmstate() != 0);
    renderer::particles::bindshadowmap();
    const GLuint reflections = !drawtex && !transparent ? renderer::raytracing::reflectiontexture() : 0;
    if(reflections)
    {
        glActiveTexture_(GL_TEXTURE0 + 17);
        glBindTexture(GL_TEXTURE_2D, reflections);
    }
    GLOBALPARAMF(rtReflectionActive, reflections ? 1.0f : 0.0f);
    if((uselocalpcss() || (usecsmpcss() && renderedcsmstate())) && drawtex != DRAWTEX_MINIMAP)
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
        glActiveTexture_(GL_TEXTURE14);
        glBindTexture(shadowatlastarget, shadowatlastex);
        glBindSampler_(14, csmpcsssampler);
    }
    glActiveTexture_(GL_TEXTURE0);
}

static inline void setlightglobals(bool transparent = false)
{
    GLOBALPARAMF(pbrparams, renderer::pbrroughnessscale, renderer::pbrspecularscale);
    GLOBALPARAMF(localpcssadaptive, localpcssadaptive);
    GLOBALPARAMF(shadowatlasscale, 1.0f/shadowatlaspacker.w, 1.0f/shadowatlaspacker.h);

    if(ao)
    {
        if(transparent || drawtex || (editmode && fullbright))
        {
            GLOBALPARAMF(aoscale, 0.0f, 0.0f);
            GLOBALPARAMF(aoparams, 1.0f, 0.0f, 1.0f, 0.0f);
        }
        else
        {
            GLOBALPARAM(aoscale, cortaoactive || aotex[2] ? vec2(1, 1) : vec2(float(aow)/vieww, float(aoh)/viewh));
            GLOBALPARAMF(aoparams, aomin, 1.0f-aomin, aosunmin, 1.0f-aosunmin);
        }
    }
    setambientlightglobals();

    if(renderedcsmstate())
    {
        binddeferredshadowparams();
        setdirectionallightglobals();
    }

    matrix4 lightmatrix;
    lightmatrix.identity();
    GLOBALPARAM(lightmatrix, lightmatrix);
}

static LocalShaderParam lightpos("lightpos"), lightcolor("lightcolor"), spotparams("spotparams"), shadowparams("shadowparams"),
                        shadowoffset("shadowoffset");
static vec4 lightposv[8], lightcolorv[8], spotparamsv[8], shadowparamsv[8];
static vec2 shadowoffsetv[8];

static LocalShaderParam emitterparams("emitterparams"), emitterx("emitterx"), emittery("emittery"), emitterpcss("emitterpcss");
static vec4 emitterparamsv[8], emitterxv[8], emitteryv[8], emitterpcssv[8];
static LocalShaderParam emitterdistance("emitterdistance");
static vec2 emitterdistancev[8];
static LocalShaderParam emittersoft("emittersoft"), emittersoftdistance("emittersoftdistance");
static vec4 emittersoftv[8];
static vec2 emittersoftdistancev[8];
static LocalShaderParam lightattenuationparam("lightattenuation");
static vec4 lightattenuationv[8];
static LocalShaderParam lightsecondaryparam("lightsecondary");
static vec4 lightsecondaryv[8];

void calclightparams(const lightinfo &l, lightshaderparams &p)
{
    lightshape shape;
    // Attached spotlights retain their existing cone and filtering.
    if(localshapes && l.ent >= 0 && !l.spot) shape = entities::getents()[l.ent]->emitter;
    vec x(1, 0, 0), y(0, 1, 0);
    if(shape.type >= LIGHT_DISK) shape.axes(x, y);
    p.emitter = vec4(shape.type, shape.radius/l.radius, shape.width*0.5f/l.radius, shape.height*0.5f/l.radius);
    p.emitterx = vec4(x, 0);
    p.emittery = vec4(y, 0);
    lightshadow shadow;
    if(l.ent >= 0) shadow = entities::getents()[l.ent]->shadow;
    int quality = shadow.quality < 0 ? localpcssquality : shadow.quality,
        blockers = shadow.blockers < 0 ? localpcssblockers : shadow.blockers,
        samples = shadow.samples < 0 ? localpcsssamples : shadow.samples;
    float distance = shadow.distance < 0 ? localpcssdist : shadow.distance,
          minpixels = shadow.minpixels < 0 ? localpcssminpixels : shadow.minpixels,
          penumbra = shadow.penumbra < 0 ? localpcssmaxpenumbra : shadow.penumbra;
    p.distance = vec2(distance, 1.0f/max(distance*0.25f, 1.0f));
    float pixels = min((l.sx2-l.sx1)*vieww, (l.sy2-l.sy1)*viewh)*0.5f;
    float lod = clamp((distance - max(l.dist-l.radius, 0.0f))*p.distance.y, 0.0f, 1.0f);
    lod *= clamp((pixels-minpixels)/max(minpixels, 1.0f), 0.0f, 1.0f);
    int mode = shadow.mode;
    if(!uselocalpcss() || mode != LIGHT_SHADOW_PCSS || drawtex == DRAWTEX_MINIMAP || l.spot || l.shadowmap < 0) lod = 0;
    p.pcss = vec4(lod, penumbra, max(1.0f, floorf(min(blockers, 8 << quality)*lod)),
                         max(1.0f, floorf(min(samples, 16 << quality)*lod)));
    float softdistance = shadow.softdistance < 0 ? localsoftshadowdist : shadow.softdistance,
          softminpixels = shadow.softminpixels < 0 ? localsoftshadowminpixels : shadow.softminpixels,
          softness = shadow.softness < 0 ? localsoftshadowsoftness : shadow.softness;
    p.softdistance = vec2(softdistance, 1.0f/max(softdistance*0.25f, 1.0f));
    float softlod = softdistance > 0 ? clamp((softdistance-max(l.dist-l.radius, 0.0f))*p.softdistance.y, 0.0f, 1.0f) : 1;
    if(softminpixels > 0) softlod *= clamp((pixels-softminpixels)/max(softminpixels, 1.0f), 0.0f, 1.0f);
    if(!localshapes || !localsoftshadow || drawtex == DRAWTEX_MINIMAP || l.spot || l.shadowmap < 0) softlod = 0;
    p.soft = vec4(mode == LIGHT_SHADOW_SOFT ? softness*softlod : -1,
                          shadow.softradius < 0 ? localsoftshadowmaxradius : shadow.softradius,
                          shadow.softsamples < 0 ? localsoftshadowsamples : shadow.softsamples, 0);
    p.attenuation = vec4(l.attenuation.exponent, l.attenuation.mindistance/l.radius, l.attenuation.edge, localattenuation && l.attenuation.enabled);
    p.position = vec4(l.o, 1).div(l.radius);
    p.color = vec4(vec(l.color).mul(2*ldrscaleb), l.nospec() ? 0 : 1);
    p.secondary = vec4(vec(l.secondarycolor).mul(2*ldrscaleb), l.secondaryradius/l.radius);
    if(l.spot > 0) p.spot = vec4(vec(l.dir).neg(), 1/(1 - cos360(l.spot)));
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
        p.shadowoffset = vec2(sm.x + 0.5f*sm.size, sm.y + 0.5f*sm.size);
    }
}

void renderer::particles::collectlighting(bool forward, bool local)
{
    collectparticlesunshadows();

    if(!forward && !local) return;
    const bool allLocalShadows = local && gpuparticleshadowquality == 3;
    const bool volumetricShadows = local && volumetric;
    // lightorder contains projected bounds and relevance ordering, before opaque depth/query rejection.
    loopv(lightorder)
    {
        const lightinfo &l = lights[lightorder[i]];
        // Quality 2 uses the local shadow budget for volumetric lights. Quality 3 also includes other shadowed lights.
        bool castsLocalShadow = l.shadowmap >= 0 && (allLocalShadows || (volumetricShadows && (l.flags & L_VOLUMETRIC)));
        if(l.radius <= 0 || (l.color.iszero() && l.secondarycolor.iszero()) || (!forward && !castsLocalShadow)) continue;
        const lightshaderparams &p = getlightparams(l);
        if(forward)
        {
            const vec4 zero(0, 0, 0, 0);
            Light light = { p.position, p.color, p.secondary, p.attenuation, l.spot ? p.spot : zero, l.shadowmap >= 0 ? p.shadow : zero,
                            l.shadowmap >= 0 ? vec4(p.shadowoffset.x, p.shadowoffset.y, 1, 0) : zero, p.emitter, p.emitterx, p.emittery };
            addlight(light, vec4(l.sx1, l.sy1, l.sx2, l.sy2), l.o, l.radius);
        }
        if(castsLocalShadow) addlocalshadow(l.o, l.radius, l.dir, l.spot, p.shadowoffset);
    }
}

int renderer::volumetrics::collectlocallights(renderer::volumetrics::locallight *destination, int maximum)
{
    int count = 0;
    loopv(lightorder)
    {
        if(count >= maximum) break;
        const lightinfo &light = lights[lightorder[i]];
        if(!(light.flags&L_VOLUMETRIC) || light.radius <= 0.0f || light.color.iszero() || light.checkquery()) continue;
        const lightshaderparams &params = getlightparams(light);
        locallight &result = destination[count++];
        result.positionRadius = vec4(light.o, light.radius);
        result.color = params.color;
        result.secondary = params.secondary;
        result.directionCone = light.spot > 0 ? params.spot : vec4(0, 0, 0, 0);
        result.attenuation = params.attenuation;
        result.shadowParams = light.shadowmap >= 0 ? params.shadow : vec4(0, 0, 0, 0);
        result.shadowOffsetFlags = vec4(light.shadowmap >= 0 ? params.shadowoffset.x : 0.0f,
                                        light.shadowmap >= 0 ? params.shadowoffset.y : 0.0f, light.shadowmap >= 0 ? 1.0f : 0.0f,
                                        light.spot > 0 ? 1.0f : 0.0f);
    }
    return count;
}

static inline void setlightparams(int i, const lightinfo &l)
{
    const lightshaderparams &p = getlightparams(l);
    emitterparamsv[i] = p.emitter;
    emitterxv[i] = p.emitterx;
    emitteryv[i] = p.emittery;
    emitterpcssv[i] = p.pcss;
    emitterdistancev[i] = p.distance;
    emittersoftv[i] = p.soft;
    emittersoftdistancev[i] = p.softdistance;
    lightattenuationv[i] = p.attenuation;
    lightposv[i] = p.position;
    lightcolorv[i] = p.color;
    lightsecondaryv[i] = p.secondary;
    if(l.spot > 0) spotparamsv[i] = p.spot;
    if(l.shadowmap >= 0)
    {
        shadowparamsv[i] = p.shadow;
        shadowoffsetv[i] = p.shadowoffset;
    }
}

static inline void setlightshader(Shader *s, int n, bool baselight, bool shadowmap, bool spotlight, bool transparent = false,
                                  bool colorshadow = false, bool avatar = false)
{
    int variant = (shadowmap ? 1 : 0) + (baselight ? 0 : 2) + (spotlight ? 4 : 0) + (transparent ? 8 : (avatar ? 24 : (colorshadow ? 16 : 0)));
    // Base rows reserve column 0 for the pass without local lights.
    s->setvariant(variant & 7 ? 0 : 1, variant);
    LOCALPARAMI(lightcount, n);
    lightpos.setv(lightposv, n);
    lightcolor.setv(lightcolorv, n);
    lightsecondaryparam.setv(lightsecondaryv, n);
    emitterparams.setv(emitterparamsv, n);
    emitterx.setv(emitterxv, n);
    emittery.setv(emitteryv, n);
    emitterpcss.setv(emitterpcssv, n);
    emitterdistance.setv(emitterdistancev, n);
    emittersoft.setv(emittersoftv, n);
    emittersoftdistance.setv(emittersoftdistancev, n);
    lightattenuationparam.setv(lightattenuationv, n);
    if(spotlight) spotparams.setv(spotparamsv, n);
    if(shadowmap)
    {
        shadowparams.setv(shadowparamsv, n);
        shadowoffset.setv(shadowoffsetv, n);
    }
}

static inline void setavatarstencil(int stencilref, bool on)
{
    glStencilFunc(GL_EQUAL, (on ? 0x40 : 0) | stencilref, !(stencilref&0x08) && msaalight==2 ? 0x47 : 0x4F);
}

static void rendersunpass(Shader *s, int stencilref, bool transparent, float bsx1, float bsy1, float bsx2, float bsy2, const uint *tilemask)
{
    if(hasDBT && depthtestlights > 1) glDepthBounds_(0, depthtestlightsclamp);

    int tx1 = max(int(floor((bsx1*0.5f+0.5f)*vieww)), 0), ty1 = max(int(floor((bsy1*0.5f+0.5f)*viewh)), 0),
        tx2 = min(int(ceil((bsx2*0.5f+0.5f)*vieww)), vieww), ty2 = min(int(ceil((bsy2*0.5f+0.5f)*viewh)), viewh);
    s->setvariant(0, transparent ? 8 : 0);
    lightquad(-1, (tx1*2.0f)/vieww-1.0f, (ty1*2.0f)/viewh-1.0f, (tx2*2.0f)/vieww-1.0f, (ty2*2.0f)/viewh-1.0f, tilemask);
    lightpassesused++;

    if(stencilref >= 0)
    {
        setavatarstencil(stencilref, true);

        s->setvariant(0, 24);
        lightquad(-1, (tx1*2.0f)/vieww-1.0f, (ty1*2.0f)/viewh-1.0f, (tx2*2.0f)/vieww-1.0f, (ty2*2.0f)/viewh-1.0f, tilemask);
        lightpassesused++;

        setavatarstencil(stencilref, false);
    }
}

static void renderlightsnobatch(Shader *s, int stencilref, bool transparent, float bsx1, float bsy1, float bsx2, float bsy2)
{
    lightsphere::enable();

    glEnable(GL_SCISSOR_TEST);

    bool outside = true;
    loop(avatarpass, stencilref >= 0 ? 2 : 1)
    {
        if(avatarpass) setavatarstencil(stencilref, true);

        loopv(lightorder)
        {
            const lightinfo &l = lights[lightorder[i]];
            float sx1 = max(bsx1, l.sx1), sy1 = max(bsy1, l.sy1),
                  sx2 = min(bsx2, l.sx2), sy2 = min(bsy2, l.sy2);
            if(sx1 >= sx2 || sy1 >= sy2 || l.sz1 >= l.sz2 || (avatarpass && l.dist - l.radius > avatarshadowdist)) continue;

            matrix4 lightmatrix = camprojmatrix;
            lightmatrix.translate(l.o);
            lightmatrix.scale(l.radius*lightradiustweak);
            GLOBALPARAM(lightmatrix, lightmatrix);

            setlightparams(0, l);

            bool colorshadow = shadowmaps.inrange(l.shadowmap) && shadowmaps[l.shadowmap].transparent;
            setlightshader(s, 1, false, l.shadowmap >= 0, l.spot > 0, transparent, colorshadow, avatarpass > 0);

            int tx1 = int(floor((sx1*0.5f+0.5f)*vieww)), ty1 = int(floor((sy1*0.5f+0.5f)*viewh)),
                tx2 = int(ceil((sx2*0.5f+0.5f)*vieww)), ty2 = int(ceil((sy2*0.5f+0.5f)*viewh));
            glScissor(tx1, ty1, tx2-tx1, ty2-ty1);

            if(hasDBT && depthtestlights > 1) glDepthBounds_(l.sz1*0.5f + 0.5f, min(l.sz2*0.5f + 0.5f, depthtestlightsclamp));

            if(camera1->o.dist(l.o) <= l.radius*lightradiustweak + nearplane + 1 && depthfaillights)
            {
                if(outside)
                {
                    outside = false;
                    glDepthFunc(GL_GEQUAL);
                    glCullFace(GL_FRONT);
                }
            }
            else if(!outside)
            {
                outside = true;
                glDepthFunc(GL_LESS);
                glCullFace(GL_BACK);
            }

            lightsphere::draw();

            lightpassesused++;
        }

        if(avatarpass) setavatarstencil(stencilref, false);
    }

    if(!outside)
    {
        outside = true;
        glDepthFunc(GL_LESS);
        glCullFace(GL_BACK);
    }

    glDisable(GL_SCISSOR_TEST);

    lightsphere::disable();
}

static void renderlightbatches(Shader *s, int stencilref, bool transparent, float bsx1, float bsy1, float bsx2, float bsy2,
                               const uint *tilemask, bool sunpass)
{
    int btx1, bty1, btx2, bty2;
    calctilebounds(bsx1, bsy1, bsx2, bsy2, btx1, bty1, btx2, bty2);
    loopv(lightbatches)
    {
        lightbatch &batch = *lightbatches[i];
        if(!batch.overlaps(btx1, bty1, btx2, bty2, tilemask)) continue;

        int n = batch.numlights;
        float sx1 = 1, sy1 = 1, sx2 = -1, sy2 = -1, sz1 = 1, sz2 = -1;
        loopj(n)
        {
            const lightinfo &l = lights[batch.lights[j]];
            setlightparams(j, l);
            l.addscissor(sx1, sy1, sx2, sy2, sz1, sz2);
        }

        bool baselight = !(batch.flags & BF_NOSUN) && !sunpass;
        if(baselight) { sx1 = bsx1; sy1 = bsy1; sx2 = bsx2; sy2 = bsy2; sz1 = -1; sz2 = 1; }
        else
        {
            sx1 = max(sx1, bsx1); sy1 = max(sy1, bsy1); sx2 = min(sx2, bsx2); sy2 = min(sy2, bsy2);
            if(sx1 >= sx2 || sy1 >= sy2 || sz1 >= sz2) continue;
        }

        if(n)
        {
            bool shadowmap = !(batch.flags & BF_NOSHADOW), spotlight = (batch.flags & BF_SPOTLIGHT) != 0,
                 colorshadow = (batch.flags & BF_SMALPHA) != 0;
            setlightshader(s, n, baselight, shadowmap, spotlight, transparent, colorshadow);
        }
        else s->setvariant(0, transparent ? 8 : 0);

        lightpassesused++;

        if(hasDBT && depthtestlights > 1) glDepthBounds_(sz1*0.5f + 0.5f, min(sz2*0.5f + 0.5f, depthtestlightsclamp));
        gle::begin(GL_QUADS);
        loopvj(batch.rects)
        {
            const lightrect &r = batch.rects[j];
            int x1 = max(int(r.x1), btx1), y1 = max(int(r.y1), bty1),
                x2 = min(int(r.x2), btx2), y2 = min(int(r.y2), bty2);
            if(x1 < x2 && y1 < y2) lightquads(sz1, sx1, sy1, sx2, sy2, x1, y1, x2, y2, tilemask);
        }
        gle::end();
    }

    if(stencilref >= 0)
    {
        setavatarstencil(stencilref, true);

        bool baselight = !sunpass;
        for(int offset = 0; baselight || offset < lightorder.length(); baselight = false)
        {
            int n = 0;
            bool shadowmap = false, spotlight = false;
            float sx1 = 1, sy1 = 1, sx2 = -1, sy2 = -1, sz1 = 1, sz2 = -1;
            for(; offset < lightorder.length(); offset++)
            {
                const lightinfo &l = lights[lightorder[offset]];
                if(l.dist - l.radius > avatarshadowdist) continue;
                if(!n)
                {
                    shadowmap = l.shadowmap >= 0;
                    spotlight = l.spot > 0;
                }
                else if(n >= lighttilebatch || (l.shadowmap >= 0) != shadowmap || (l.spot > 0) != spotlight) break;
                setlightparams(n++, l);
                l.addscissor(sx1, sy1, sx2, sy2, sz1, sz2);
            }
            if(baselight) { sx1 = bsx1; sy1 = bsy1; sx2 = bsx2; sy2 = bsy2; sz1 = -1; sz2 = 1; }
            else
            {
                if(!n) break;
                sx1 = max(sx1, bsx1); sy1 = max(sy1, bsy1); sx2 = min(sx2, bsx2); sy2 = min(sy2, bsy2);
                if(sx1 >= sx2 || sy1 >= sy2 || sz1 >= sz2) continue;
            }

            if(n) setlightshader(s, n, baselight, shadowmap, spotlight, false, false, true);
            else s->setvariant(0, 24);

            if(hasDBT && depthtestlights > 1) glDepthBounds_(sz1*0.5f + 0.5f, min(sz2*0.5f + 0.5f, depthtestlightsclamp));
            lightquad(sz1, sx1, sy1, sx2, sy2, tilemask);
            lightpassesused++;
        }

        setavatarstencil(stencilref, false);
    }
}

void renderlights(float bsx1, float bsy1, float bsx2, float bsy2, const uint *tilemask,
                  int stencilmask, int msaapass, bool transparent)
{
    lightdebug::scope lighttimer(lightdebug::LIGHTS);
    if(drawtex != DRAWTEX_MINIMAP && !deferredlightshader) loaddeferredlightshaders();
    Shader *s = drawtex == DRAWTEX_MINIMAP ? deferredminimapshader :
                (msaapass <= 0 ? deferredlightshader : (msaapass > 1 ? deferredmsaasampleshader : deferredmsaapixelshader));
    if(!s || s == nullshader) return;
    renderer::hmm::profiletimer profiletimer(renderer::hmm::PROFILE_LIGHTS);
    const bool shared = renderer::profiling::recordingframe && profiletimer.share(renderer::profiling::LIGHTING);
    renderer::profiling::Scope gputimer(renderer::profiling::LIGHTING, !shared);

    bool depth = true;
    if(!depthtestlights) { glDisable(GL_DEPTH_TEST); depth = false; }
    else glDepthMask(GL_FALSE);

    bindlighttexs(msaapass, transparent);
    setlightglobals(transparent);

    gle::defvertex(3);

    bool avatar = useavatarmask() && !transparent && !drawtex;
    int stencilref = -1;
    if(msaapass == 1 && ghasstencil)
    {
        int tx1 = max(int(floor((bsx1*0.5f+0.5f)*vieww)), 0), ty1 = max(int(floor((bsy1*0.5f+0.5f)*viewh)), 0),
            tx2 = min(int(ceil((bsx2*0.5f+0.5f)*vieww)), vieww), ty2 = min(int(ceil((bsy2*0.5f+0.5f)*viewh)), viewh);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        if(stencilmask) glStencilFunc(GL_EQUAL, stencilmask|0x08, 0x07);
        else
        {
            glStencilFunc(GL_ALWAYS, 0x08, ~0);
            glEnable(GL_STENCIL_TEST);
        }
        if(avatar) glStencilMask(~0x40);
        if(depthtestlights && depth) { glDisable(GL_DEPTH_TEST); depth = false; }
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        SETSHADER(msaaedgedetect);
        lightquad(-1, (tx1*2.0f)/vieww-1.0f, (ty1*2.0f)/viewh-1.0f, (tx2*2.0f)/vieww-1.0f, (ty2*2.0f)/viewh-1.0f, tilemask);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilFunc(GL_EQUAL, stencilref = stencilmask, (avatar ? 0x40 : 0) | (msaalight==2 ? 0x07 : 0x0F));
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        if(avatar) glStencilMask(~0);
        else if(msaalight==2 && !stencilmask) glDisable(GL_STENCIL_TEST);
    }
    else if(msaapass == 2)
    {
        if(ghasstencil) glStencilFunc(GL_EQUAL, stencilref = stencilmask|0x08, avatar ? 0x4F : 0x0F);
        if(msaalight==2) { glSampleMaski_(0, 2); glEnable(GL_SAMPLE_MASK); }
    }
    else if(ghasstencil && (stencilmask || avatar))
    {
        if(!stencilmask) glEnable(GL_STENCIL_TEST);
        glStencilFunc(GL_EQUAL, stencilref = stencilmask, avatar ? 0x4F : 0x0F);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    }

    if(!avatar) stencilref = -1;

    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_BLEND);

    if(hasDBT && depthtestlights > 1) glEnable(GL_DEPTH_BOUNDS_TEST_EXT);

    bool sunpass = !lighttilebatch || drawtex == DRAWTEX_MINIMAP || (renderedcsmstate() && batchsunlight <= (gi && giscale && gidist ? 1 : 0));
    if(sunpass)
    {
        if(depthtestlights && depth) { glDisable(GL_DEPTH_TEST); depth = false; }
        rendersunpass(s, stencilref, transparent, bsx1, bsy1, bsx2, bsy2, tilemask);
    }

    if(depthtestlights && !depth) { glEnable(GL_DEPTH_TEST); depth = true; }

    if(!lighttilebatch || drawtex == DRAWTEX_MINIMAP)
    {
        renderlightsnobatch(s, stencilref, transparent, bsx1, bsy1, bsx2, bsy2);
    }
    else
    {
        renderlightbatches(s, stencilref, transparent, bsx1, bsy1, bsx2, bsy2, tilemask, sunpass);
    }

    if(msaapass == 1 && ghasstencil)
    {
        if(msaalight==2 && !stencilmask && !avatar) glEnable(GL_STENCIL_TEST);
    }
    else if(msaapass == 2)
    {
        if(ghasstencil && !stencilmask) glDisable(GL_STENCIL_TEST);
        if(msaalight==2) glDisable(GL_SAMPLE_MASK);
    }
    else if(avatar && !stencilmask) glDisable(GL_STENCIL_TEST);

    if((uselocalpcss() || (usecsmpcss() && renderedcsmstate())) && drawtex != DRAWTEX_MINIMAP) { glBindSampler_(13, 0); glBindSampler_(14, 0); }

    glDisable(GL_BLEND);

    if(!depthtestlights) glEnable(GL_DEPTH_TEST);
    else
    {
        glDepthMask(GL_TRUE);
        if(hasDBT && depthtestlights > 1) glDisable(GL_DEPTH_BOUNDS_TEST_EXT);
    }
}

void shademinimap(const vec &color)
{
    GLERROR;

    glBindFramebuffer_(GL_FRAMEBUFFER, msaalight ? mshdrfbo : hdrfbo);
    glViewport(0, 0, vieww, viewh);

    if(color.x >= 0)
    {
        glClearColor(color.x, color.y, color.z, 0);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    renderlights(-1, -1, 1, 1, NULL, 0, msaalight ? -1 : 0);
    GLERROR;
}

void shademodelpreview(int x, int y, int w, int h, bool background, bool scissor)
{
    GLERROR;

    glBindFramebuffer_(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, hudw, hudh);

    if(msaalight) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mscolortex);
    else glBindTexture(GL_TEXTURE_RECTANGLE, gcolortex);
    glActiveTexture_(GL_TEXTURE1);
    if(msaalight) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msnormaltex);
    else glBindTexture(GL_TEXTURE_RECTANGLE, gnormaltex);
    glActiveTexture_(GL_TEXTURE3);
    if(msaalight) glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msdepthtex);
    else glBindTexture(GL_TEXTURE_RECTANGLE, gdepthtex);
    glActiveTexture_(GL_TEXTURE0);

    float lightscale = 2.0f*ldrscale;
    GLOBALPARAMF(lightscale, 0.1f*lightscale, 0.1f*lightscale, 0.1f*lightscale, lightscale);
    GLOBALPARAM(sunlightdir, vec(0, -1, 2).normalize());
    GLOBALPARAMF(sunlightcolor, 0.6f*lightscale, 0.6f*lightscale, 0.6f*lightscale);
    GLOBALPARAMF(pbrparams, renderer::pbrroughnessscale, renderer::pbrspecularscale);

    SETSHADER(modelpreview);

    LOCALPARAMF(cutout, background ? -1 : 0);

    if(scissor) glEnable(GL_SCISSOR_TEST);

    int sx = clamp(x, 0, hudw), sy = clamp(y, 0, hudh),
        sw = clamp(x + w, 0, hudw) - sx, sh = clamp(y + h, 0, hudh) - sy;
    float sxk = 2.0f/hudw, syk = 2.0f/hudh, txk = vieww/float(w), tyk = viewh/float(h);
    hudquad(sx*sxk - 1, sy*syk - 1, sw*sxk, sh*syk, (sx-x)*txk, (sy-y)*tyk, sw*txk, sh*tyk);

    if(scissor) glDisable(GL_SCISSOR_TEST);

    GLERROR;
}

void preparedeferredlightshaders()
{
    if(!renderer::lighting::lighting && !deferredlightshader) loaddeferredlightshaders();
    if(drawtex == DRAWTEX_MINIMAP && !deferredminimapshader) deferredminimapshader = loaddeferredlightshader(msaalight ? "mM" : "m");
}

void shadeopaquelights()
{
    if(renderer::lighting::physical())
    {
        const bool shareddepth = !gdepthformat && (!msaasamples || msaalight);
        const GLuint shadowoffset = deferredshadowoffset(msaasamples != 0, true);
        setambientlightglobals();
        renderer::lighting::shadeopaque({ msaasamples ? mscolortex : gcolortex, msaasamples ? msnormaltex : gnormaltex,
                                          msaasamples ? msdepthtex : gdepthtex, shadowoffset, shareddepth, ghasstencil > 1 });
    }
    else if(msaasamples && (msaalight || !drawtex))
    {
        if((ghasstencil && msaaedgedetect) || msaalight==2) loopi(2) renderlights(-1, -1, 1, 1, NULL, 0, i+1);
        else renderlights(-1, -1, 1, 1, NULL, 0, drawtex ? -1 : 3);
    }
    else renderlights();
}
