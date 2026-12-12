#include "hdr.h"
#include "renderer.h"
#include "shadows/shadows.h"
#include "volumetrics.h"
#include "lighting/deferred.h"
#include "lighting/lighting.h"
#include "lighting/lights.h"
#include "particles/particles.h"
#include "profiler.h"
#include "raytracing/raytracing.h"

extern int volumetric;
extern int rhrect, smgather;
extern GlobalShaderParamState *getglobalparam(const char *name);

namespace renderer
{
    void setlightingdriverdefaults(bool amd, bool nvidia, bool intel, bool mesa)
    {
        if(amd)
        {
            if(glversion < 400) rhrect = 1; // Avoid the 3D framebuffer stalls on legacy Catalyst.
        }
        else if(!nvidia && intel)
        {
            if(mesa) batchsunlight = 0; // Avoid the combined sun batch slowdown on Mesa.
            else smgather = 1; // Native comparison filtering is slow on the proprietary Intel driver.
        }
    }

    static SunShadowDemand sunshadowdemand(bool early)
    {
        if(!csmshadowmap || getdirectionallightcolor().iszero()) return SunShadowDemand::None;
        if(!lighting::physical() || debugshadowatlas || useradiancehints()) return SunShadowDemand::Required;
        if(::volumetric || (particles::gpuparticles && particles::initialized() &&
                            particles::gpuparticleslighting && particles::gpuparticleslightingquality) ||
           raytracing::opaquereflectionsneedcsm())
            return SunShadowDemand::Required;

        if(early) return SunShadowDemand::Deferred;
        const bool transparent = (transmdlsx1 < transmdlsx2 && transmdlsy1 < transmdlsy2) || findalphavas() || findmaterials();
        return transparent ? SunShadowDemand::Required : SunShadowDemand::None;
    }

    static bool deferlocalshadowmaps()
    {
        return lighting::physical() && !debugshadowatlas;
    }

    void renderscenedirectshadows()
    {
        rendershadowatlas(sunshadowdemand(false), deferlocalshadowmaps());
    }

    bool reflectionshadowatlasrect()
    {
        return shadowatlastarget == GL_TEXTURE_RECTANGLE;
    }

    unsigned int bindreflectionshadowinputs(int shadowunit, int &cascades, bool direct)
    {
        setambientlightglobals();
        if(direct) setdirectionallightglobals();
        cascades = 0;
        return direct ? bindreflectioncsm(shadowunit, cascades) : 0;
    }

    void uploadreflectionshadowuniforms(const ReflectionShadowUniforms &uniforms, int cascades)
    {
        glUniformMatrix3fv_(uniforms.matrix, 1, GL_FALSE, getglobalparam("csmmatrix")->fval);
        glUniform4fv_(uniforms.transform, cascades, getglobalparam("csmtc")->fval);
        glUniform3fv_(uniforms.offset, cascades, getglobalparam("csmoffset")->fval);
        glUniform2fv_(uniforms.depth, 1, getglobalparam("csmz")->fval);
        glUniform2fv_(uniforms.atlasscale, 1, getglobalparam("shadowatlasscale")->fval);
    }

    void beginframe()
    {
        raytracing::require(raytracing::REFLECTIONS, !mainmenu && raytracing::reflectionsneedscene());
        raytracing::update();
        advanceshadowframe();
    }

    void initworldlighting()
    {
        clearshadowcache();
        if(!lighting::raytracedlighting) loaddeferredlightshaders();
    }

    void clearworldlighting()
    {
        clearshadowcache();
        cleardeferredlightshaders();
    }

    VARP(bloom, 0, 1, 1);
    FVARR(bloomstrength, 0.0f, 2.0f, 8.0f);
    FVARP(bloomthreshold, 0.0f, 1.0f, 64.0f);
    FVARP(bloomsoftknee, 0.0f, 0.5f, 1.0f);
    VARR(tonemap, 0, 2, 7);
    FVARR(exposure, 0.01f, 1.0f, 16.0f);
    VARFP(eyeadaptation, 0, 1, 1, reseteyeadaptation());
    FVARP(eyeadaptsensitivity, 0.001f, 0.18f, 4.0f);
    FVARP(eyeadaptbrightenspeed, 0.01f, 1.0f, 20.0f);
    FVARP(eyeadaptdarkenspeed, 0.01f, 3.0f, 20.0f);
    FVARP(eyeadaptminexposure, 0.01f, 0.25f, 16.0f);
    FVARP(eyeadaptmaxexposure, 0.01f, 4.0f, 64.0f);
    VARP(eyeadaptationdebug, 0, 0, 1);
    // 0 final, 1 raw HDR, 2 mask, 3-7 bloom mips, 8 reconstructed bloom.
    VARP(debug, 0, 0, 8);

    bool processhdr(GLuint hdrtex, int width, int height, GLuint outfbo, int aatype)
    {
        if(width <= 0 || height <= 0 || !preparehdr(width, height, bloom || (debug >= 2 && debug <= 8))) return false;

        if(eyeadaptation && !updateeyeadaptation(hdrtex, width, height)) return false;

        if(bloom || (debug >= 2 && debug <= 8))
        {
            if(!renderbloom(hdrtex, width, height)) return false;
        }

        if(!combinehdr(hdrtex, width, height)) return false;
        return tonemaphdr(outfbo, width, height, aatype);
    }

    void cleanup()
    {
        volumetrics::cleanup();
        cleanupbloom();
        cleanupeyeadaptation();
        cleanuptonemap();
    }
}

void shadesky()
{
    renderer::profiling::Scope gputimer(renderer::profiling::SKY);
    glBindFramebuffer_(GL_FRAMEBUFFER, msaalight ? mshdrfbo : hdrfbo);
    glViewport(0, 0, vieww, viewh);

    drawskybox((hdrclear > 0 ? hdrclear-- : msaalight) > 0);
}

void shadegbuffer()
{
    if(msaasamples && !msaalight && !drawtex) resolvemsaadepth();
    GLERROR;

    timer *shcputimer = begintimer("deferred shading", false);
    timer *shtimer = begintimer("deferred shading");

    shadesky();

    shadeopaquelights();
    GLERROR;

    if(!drawtex)
    {
        renderstains(STAINBUF_OPAQUE, false);
        renderstains(STAINBUF_MAPMODEL, false);
    }

    endtimer(shtimer);
    endtimer(shcputimer);
}

void workinoq()
{
    beginshadowqueries();
    collectlights(renderer::deferlocalshadowmaps());

    if(drawtex) return;

    renderer::raytracing::begininstances();
    game::rendergame();
    renderer::raytracing::endinstances();

    renderqueryshadows(renderer::sunshadowdemand(true));
}
