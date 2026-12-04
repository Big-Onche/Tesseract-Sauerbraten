#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        // Particle performance profiling
        VARFP(gpuparticlesprofile, 0, 0, 3, { if(!gpuparticlesprofile) profilesuspend(); });
        VARP(gpuparticlesprofilehistory, 30, 120, 600);
        VARP(gpuparticlesprofileinterval, 50, 250, 2000);
        VARP(gpuparticlesprofilegraph, 0, 1, 1);
        VARP(gpuparticlesprofilememory, 0, 1, 1);
        VARP(gpuparticlesprofileeffects, 0, 0, 2);
        VARP(gpuparticlesprofilemaxeffects, 1, 16, 128);
        VARP(gpuparticlesprofilex, 0, 1, 100);
        VARP(gpuparticlesprofiley, 0, 2, 100);
        FVARP(gpuparticlesprofilescale, 0.5f, 1.0f, 3.0f);
        FVARP(gpuparticlesprofilebudget, 0.1f, 4.0f, 50.0f);
        ICOMMAND(gpuparticlesprofileview, "ii", (int *page, int *offset), profileview(*page, *offset));
        ICOMMAND(gpuparticlesprofilefilter, "s", (char *name), profilefilter(name));
        ICOMMAND(gpuparticlesisolate, "s", (char *name), profileisolate(name));
        ICOMMAND(gpuparticlesprofilecapture, "i", (int *frames), profilecapture(*frames));
        ICOMMAND(gpuparticlesprofileexport, "s", (char *filename), profileexport(filename));
        ICOMMAND(gpuparticlesprofilereset, "", (), profilereset());

        // Backend and particle pool
        VARFP(gpuparticles, 0, 0, 1, reinitialize());
        VARFP(gpuparticlesmax, MIN_CAPACITY, 262144, MAX_PARTICLE_CAPACITY, { if(gpuparticles) reinitialize(); });

        // Trails
        VARFP(gpuparticletrails, 0, 1, 1, { if(gpuparticles) reinitialize(); });
        VARFP(gpuparticletrailsmax, 256, 16384, 262144, { if(gpuparticles) reinitialize(); });
        VARFP(gpuparticletrailsegments, 2, 16, 64, { if(gpuparticles) reinitialize(); });
        VARP(gpuparticletracers, 0, 1, 1);
        FVARP(gpuparticletracerspeedscale, 0.1f, 1.0f, 10.0f);
        FVARP(gpuparticletracerstrength, 0.0f, 1.0f, 4.0f);
        FVARP(gpuparticletracerchance, 0.0f, 1.0f, 1.0f);
        VAR(gpuparticletrailsdebug, 0, 0, 4);
        ICOMMAND(gpuparticletrailsstats, "", (), requesttrailstats());

        // Physics simulation
        VARFP(gpuphysics, 0, 1, 1, { if(!gpuphysics) raytracing::require(raytracing::PARTICLE_COLLISIONS, false); });
        VARP(gpuphysicshz, 30, 60, 240);
        VARP(gpuphysicsmaxsubsteps, 1, 4, 16);

        // Gravity
        FVARP(gpuparticlegravityx, -10000, 0, 10000);
        FVARP(gpuparticlegravityy, -10000, 0, 10000);
        FVARP(gpuparticlegravityz, -10000, -9.81f, 10000);

        // Wind and environmental forces
        FVARP(gpuparticlewindx, -1, 1, 1);
        FVARP(gpuparticlewindy, -1, 0, 1);
        FVARP(gpuparticlewindz, -1, 0, 1);
        FVARP(gpuparticlewindstrength, 0, 0, 10000);
        FVARP(gpuparticlewindturbulence, 0, 0, 10000);

        // World geometry collisions
        VARFP(gpuparticlecollisions, 0, 1, 1, { if(!gpuparticlecollisions) raytracing::require(raytracing::PARTICLE_COLLISIONS, false); });

        VARP(gpuparticlesdeformation, 0, 1, 1);
        VARP(gpuparticlesdeformationquality, 0, 2, 3);
        FVARP(gpuparticlesdeformationscale, 0, 1, 4);
        FVARP(gpuparticlesdeformationnoisescale, 0.125f, 1, 8);
        ICOMMAND(gpuparticletexturemaskavailable, "", (), intret(1));

        // Early particle fragment rejection
        FVARP(gpuparticlesalphathreshold, 0, 0.03f, 0.1f);

        // Dynamic lighting
        VARP(gpuparticleslighting, 0, 1, 1);
        VARP(gpuparticleslightingquality, 0, 2, 3);
        FVARP(gpuparticleslightingneardistance, 0, 16, 16384);
        FVARP(gpuparticleslightingfadedistance, 0, 16, 16384);
        FVARP(gpuparticlesunscale, 0, 1, 16);
        VARP(gpuparticlesmaxlights, 1, 8, 32);

        // Optical shadows and transmittance
        VARFP(gpuparticleshadows, 0, 1, 1, { if(!gpuparticleshadows) cleanupshadowmap(); });
        VARP(gpuparticleshadowres, 512, 512, 2048);
        VARP(gpuparticleshadowslices, 2, 2, 16);
        VARP(gpuparticleshadowquality, 0, 2, 3);
        VARP(gpuparticleshadowmaxlights, 0, 4, MAX_LOCAL_SHADOWS);
        VARP(gpuparticleselfshadows, 0, 1, 1);
        VARP(gpuparticleshadowfilter, 0, 1, 1);

        // Particle refraction and heat distortion
        VARFP(gpuparticlesdistortion, 0, 1, 1, cleanupdistortion());
        VARFP(gpuparticlesdistortionquality, 0, 2, 3, cleanupdistortion());
        FVARP(gpuparticlesdistortionstrength, 0, 1, 4);
        FVARP(gpuparticlesdistortionmaxoffset, 0, 24, 128);
        VARP(gpuparticlesdistortiondepthaware, 0, 1, 1);
        VAR(gpuparticlesdistortiondebug, 0, 0, 5);
        ICOMMAND(gpuparticlesdistortionstats, "", (), requestdistortionstats());

        // Hardware capability queries
        ICOMMAND(gpuparticleopticalavailable, "", (), intret(glcomputeversion && hasSSBO && hasAFBO && hasTF && glFramebufferTexture3D_));

        // Shader registration
        COMMANDN(gpuparticleshader, registershadersource, "ss");

        // Material and emitter definitions
        ICOMMAND(particlematerial, "ss", (char *name, char *body), registerdefinition(MATERIAL, name, body));
        ICOMMAND(particleemitter, "ss", (char *name, char *body), registerdefinition(EMITTER, name, body));
        ICOMMAND(particlelegacy, "ss", (char *name, char *emitter), registerdefinition(LEGACY_MAPPING, name, emitter));
        ICOMMAND(gpuparticlesreload, "", (), reloaddefinitionscommand());

        // Particle emission and emitter lifecycle
        COMMANDN(particleburst, emitburst, "sfff");
        COMMANDN(particleemitterstart, startemitter, "sfff");
        ICOMMAND(particleemitterstop, "i", (int *id), stopemitter(id));

        // Emitter transforms and ownership
        ICOMMAND(particleemittermove, "ifff", (int *id, float *x, float *y, float *z), moveemitter(id, x, y, z));
        ICOMMAND(particleemitterorient, "ifff", (int *id, float *yaw, float *pitch, float *roll), orientemitter(id, yaw, pitch, roll));
        ICOMMAND(particleemitterowner, "ii", (int *id, int *owner), setemitterowner(id, owner));

        // Registry inspection
        ICOMMAND(gpuparticlesmaterials, "", (), listmaterials());
        ICOMMAND(gpuparticlesemitters, "", (), listemitters());
        ICOMMAND(gpuparticlesinstances, "", (), listinstances());
        ICOMMAND(gpuparticleslegacyfallbacks, "", (), listlegacyfallbacks());

        // Debug visualization
        VARFP(gpuparticlesdebug, 0, 0, 1, { if(gpuparticlesdebug && shadersloaded()) report(); });
        VARP(gpuparticlecollisiondebug, 0, 0, 1);
        VAR(gpuparticleslightingdebug, 0, 0, 6);
        VAR(gpuparticleshadowdebug, 0, 0, 16);
        VAR(gpuparticleshadowdebugprojection, 0, 0, MAX_SUN_SHADOWS + MAX_LOCAL_PROJECTIONS - 1);

        // Performance statistics
        ICOMMAND(gpuparticlesstats, "", (), requeststats());
        ICOMMAND(gpuparticlesoitstats, "", (), requestoitstats());
        ICOMMAND(gpuparticlecollisionstats, "", (), requestcollisionstats());
        ICOMMAND(gpuparticleshadowstats, "", (), requestshadowstats());

        // Testing and maintenance
        COMMANDN(gpuparticlestest, emitdemo, "i");
        ICOMMAND(gpuparticlesclear, "", (), reset());
    }
}
