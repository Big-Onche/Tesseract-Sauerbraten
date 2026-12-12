#ifndef SAUERRACT_SHADOWSAMPLING_H
#define SAUERRACT_SHADOWSAMPLING_H

#include "shadowresources.h"

extern int localpcss;
extern int localpcssadaptive;
extern int localpcssquality;
extern int localpcssblockers;
extern int localpcsssamples;
extern int localsoftshadow;
extern int localsoftshadowsamples;
extern float localpcssmaxpenumbra;
extern float localpcssdist;
extern float localpcssminpixels;
extern float localsoftshadowsoftness;
extern float localsoftshadowmaxradius;
extern float localsoftshadowdist;
extern float localsoftshadowminpixels;
extern int localshapes;

static inline bool uselocalpcss()
{
    return localshapes && localpcss && glGenSamplers_ && glDeleteSamplers_ && glBindSampler_ && glSamplerParameteri_;
}

static inline void calclocalshadowfilter(const lightinfo &l, lightshaderparams &p)
{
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
        p.shadowoffset = vec2(sm.x + 0.5f*sm.size, sm.y + 0.5f*sm.size);
    }
}

#endif
