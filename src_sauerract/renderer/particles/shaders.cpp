#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static const char * const sourcenames[] =
        {
            "shared", "initialize", "emit", "prepare", "simulate", "drawcommands", "scatter", "sort", "shadowcull", "shadowfilter",
            "trailreset", "trailcollect", "trailprefix", "trailscatter",
            "vertex", "fragment", "collisiondebugvertex", "collisiondebugfragment", "lighting", "shadowvertex", "shadowfragment",
            "shadowdebugvertex", "shadowdebugfragment", "shadowmaskvertex", "shadowmaskfragment", "scenedepth", "depthreduce", "composition",
            "distortionfragment", "distortionreconstruct", "distortionresolve", "profilecensus"
        };

        enum { SHARED_SOURCE = 0, FIRST_KERNEL_SOURCE, VERTEX_SOURCE = FIRST_KERNEL_SOURCE + NUM_KERNELS, FRAGMENT_SOURCE,
               DEBUG_VERTEX_SOURCE, DEBUG_FRAGMENT_SOURCE, LIGHTING_SOURCE, SHADOW_VERTEX_SOURCE, SHADOW_FRAGMENT_SOURCE,
               SHADOW_DEBUG_VERTEX_SOURCE, SHADOW_DEBUG_FRAGMENT_SOURCE, SHADOW_MASK_VERTEX_SOURCE, SHADOW_MASK_FRAGMENT_SOURCE,
               SCENE_DEPTH_SOURCE, DEPTH_REDUCE_SOURCE, COMPOSITION_SOURCE, DISTORTION_FRAGMENT_SOURCE,
               DISTORTION_RECONSTRUCT_SOURCE, DISTORTION_RESOLVE_SOURCE, PROFILE_CENSUS_SOURCE, NUM_SOURCES };
        static_assert(sizeof(sourcenames) / sizeof(sourcenames[0]) == NUM_SOURCES, "Invalid particle shader stage list");
        static char *sources[NUM_SOURCES] = {};

        static ShaderPrograms programs = {};
        static bool loadingdiagnostics = false, collisiondebugattempted = false, shadowdebugattempted = false;

        const ShaderPrograms &detail::shaderprograms()
        {
            return programs;
        }

        void detail::registershadersource(char *name, char *source)
        {
            loopi(NUM_SOURCES) if(!strcmp(name, sourcenames[i]))
            {
                DELETEA(sources[i]);
                sources[i] = newstring(source);
                if(!loadingdiagnostics && shadersloaded() && gpuparticles) reinitialize();
                return;
            }
            conoutf(CON_WARN, "[GPU Particles] Unknown shader stage %s", name);
        }

        static void formatshaderdefines(char (&defines)[512])
        {
            formatstring(defines, "#define GPU_PARTICLE_WORKGROUP_SIZE %d\n#define BATCH_COUNT %d\n#define DEPTH_BINS %d\n"
                                  "#define CURVE_SAMPLES %d\n#define LEGACY_STREAK %du\n#define LEGACY_ICON %du\n#define LEGACY_ICON_GREY %du\n"
                                  "#define LEGACY_BATCHES %d\n#define LEGACY_FEW_MASK %uu\n#define COLLISION_EVENT_CAPACITY %d\n"
                                  "#define SORT_TILE %d\n#define SORT_FINAL_STAGE %d\n"
                                  "#define LEGACY_HAZE %du\n#define LEGACY_MUZZLE_HAZE %du\n#define MAX_DISTORTION_OWNERS %d\n",
                         poolworkgroupsize(), END_BATCHES, DEPTH_BINS, CURVE_SAMPLES, PART_STREAK, PART_HUD_ICON, PART_HUD_ICON_GREY, LEGACY_BATCHES,
                         (7u << PART_FIREBALL1) | (1u << PART_HUD_ICON) | (1u << PART_HUD_ICON_GREY) |
                         (1u << PART_HAZE_NOISE) | (1u << PART_HAZE_MUZZLE_FLASH),
                         MAX_COLLISION_EVENTS, SORT_TILE, SORT_FINAL_STAGE, PART_HAZE_NOISE, PART_HAZE_MUZZLE_FLASH, MAX_DISTORTION_OWNERS);
        }

        static const char *graphicsversion()
        {
            return glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_shader_storage_buffer_object : require\n";
        }

        static void loaddiagnosticsources(const char *name)
        {
            loadingdiagnostics = true;
            execident(name);
            loadingdiagnostics = false;
        }

        bool detail::ensurecollisiondebugprogram()
        {
            if(collisiondebugattempted) return programs.debugprogram != 0;
            collisiondebugattempted = true;
            if(!sources[DEBUG_VERTEX_SOURCE] || !sources[DEBUG_FRAGMENT_SOURCE])
                loaddiagnosticsources("gpuparticlecollisiondebugshaders");
            if(!sources[DEBUG_VERTEX_SOURCE] || !sources[DEBUG_FRAGMENT_SOURCE]) return false;

            char defines[512];
            formatshaderdefines(defines);
            const char *version = graphicsversion();
            const char *vertex[] = { version, defines, sources[SHARED_SOURCE], sources[DEBUG_VERTEX_SOURCE] };
            const char *fragment[] = { version, sources[DEBUG_FRAGMENT_SOURCE] };
            programs.debugprogram = compilerawgraphicsprogram("gpuparticle_collision_debug", vertex, 4, fragment, 2);
            if(!programs.debugprogram) return false;
            programs.uniforms.debugview = glGetUniformLocation_(programs.debugprogram, "debugViewProjection");
            programs.uniforms.debugscale = glGetUniformLocation_(programs.debugprogram, "debugScale");
            return true;
        }

        bool detail::ensureshadowdebugprogram()
        {
            if(shadowdebugattempted) return programs.shadowdebugprogram != 0;
            shadowdebugattempted = true;
            if(!sources[SHADOW_DEBUG_VERTEX_SOURCE] || !sources[SHADOW_DEBUG_FRAGMENT_SOURCE])
                loaddiagnosticsources("gpuparticleshadowdebugshaders");
            if(!sources[SHADOW_DEBUG_VERTEX_SOURCE] || !sources[SHADOW_DEBUG_FRAGMENT_SOURCE]) return false;

            const char *version = graphicsversion();
            const char *vertex[] = { version, sources[SHADOW_DEBUG_VERTEX_SOURCE] };
            const char *fragment[] = { version, sources[SHADOW_DEBUG_FRAGMENT_SOURCE] };
            programs.shadowdebugprogram = compilerawgraphicsprogram("gpuparticle_optical_debug", vertex, 2, fragment, 2);
            return programs.shadowdebugprogram != 0;
        }

        bool detail::compileprograms()
        {
            loopi(SCENE_DEPTH_SOURCE)
            {
                if(!trailsavailable() && i >= FIRST_KERNEL_SOURCE + TRAIL_RESET && i < VERTEX_SOURCE) continue;
                if(i == DEBUG_VERTEX_SOURCE || i == DEBUG_FRAGMENT_SOURCE || i == SHADOW_DEBUG_VERTEX_SOURCE ||
                   i == SHADOW_DEBUG_FRAGMENT_SOURCE) continue;
                if(sources[i] && sources[i][0]) continue;
                conoutf(CON_ERROR, "[GPU Particles] Missing shader stage %s", sourcenames[i]);
                return false;
            }

            const char *computeversion = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_compute_shader : require\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            char defines[512];
            formatshaderdefines(defines);
            char traildefines[160];
            formatstring(traildefines, "#define PARTICLE_TRAIL_PASS\n#define TRAIL_SAMPLES %d\n#define TRAIL_BINDING %d\n"
                                      "#define TRAIL_DEBUG_MILLIS %d\n", gpuparticletrailsegments + 1, TRAIL_BINDING, TRAIL_DEBUG_MILLIS);
            loopi(NUM_KERNELS)
            {
                if(i >= TRAIL_RESET && !trailsavailable()) continue;
                if(i == SHADOW_FILTER && !glBindImageTexture_) continue;
                int source = FIRST_KERNEL_SOURCE + i;
                const char *worlddefines = i == SIMULATE && worldcollisionsavailable() ? "#define WORLD_COLLISION 1\n" : "";
                const char *trail = trailsavailable() && (i == SPAWN || i == SIMULATE || i >= TRAIL_RESET) ? traildefines : "";
                const char *list = i >= TRAIL_RESET ? "#define PARTICLE_TRAIL_LIST\n" : "";
                const char *parts[] = { computeversion, defines, worlddefines, trail, list, sources[SHARED_SOURCE], sources[source] };
                programs.kernels[i] = compilecomputeprogram(sourcenames[source], parts, sizeof(parts) / sizeof(parts[0]));
                if(!programs.kernels[i]) return false;
            }

            const char *vertexversion = graphicsversion();
            const char *particledefines = "#define PARTICLE_DEFORMATION_PASS\n#define PARTICLE_TEXTURE_SHADOWS\n";
            const char *vertex[] = { vertexversion, defines, particledefines, trailsavailable() ? traildefines : "",
                                     trailsavailable() ? "#define PARTICLE_TRAIL_VERTEX\n" : "",
                                     sources[SHARED_SOURCE], sources[LIGHTING_SOURCE], sources[VERTEX_SOURCE] };
            const char *fragment[] = { vertexversion, defines, particledefines, "#define PARTICLE_TRANSPARENCY_PASS\n",
                                       trailsavailable() ? "#define PARTICLE_TRAIL_FRAGMENT\n" : "",
                                       sources[SHARED_SOURCE], sources[LIGHTING_SOURCE], sources[FRAGMENT_SOURCE] };
            programs.drawprogram =
                compilerawgraphicsprogram("gpuparticle_billboards", vertex, sizeof(vertex) / sizeof(vertex[0]),
                                          fragment, sizeof(fragment) / sizeof(fragment[0]));
            if(!programs.drawprogram) return false;
            programs.drawisolation = glGetUniformLocation_(programs.drawprogram, "particleProfileIsolation");
            if(trailsavailable())
            {
                programs.trailspawnclock = glGetUniformLocation_(programs.kernels[SPAWN], "trailClock");
                programs.trailsimclock = glGetUniformLocation_(programs.kernels[SIMULATE], "trailClock");
                programs.trailreset = glGetUniformLocation_(programs.kernels[TRAIL_RESET], "resetTrailPool");
                programs.trailcollectdebug = glGetUniformLocation_(programs.kernels[TRAIL_COLLECT], "trailDebug");
                programs.trailcollectclock = glGetUniformLocation_(programs.kernels[TRAIL_COLLECT], "trailClock");
                programs.traildrawclock = glGetUniformLocation_(programs.drawprogram, "trailClock");
                programs.trailrender = glGetUniformLocation_(programs.drawprogram, "trailRender");
                programs.traildebug = glGetUniformLocation_(programs.drawprogram, "trailDebug");
                programs.trailviewport = glGetUniformLocation_(programs.drawprogram, "trailViewport");
            }
            GLint previousprogram = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &previousprogram);
            glUseProgram_(programs.drawprogram);
            glUniform1i_(glGetUniformLocation_(programs.drawprogram, "tex12"), 12);
            glUniform1i_(glGetUniformLocation_(programs.drawprogram, "tex15"), 15);
            glUseProgram_(previousprogram);
            const char *shadowvertex[] = { vertexversion, defines, particledefines, sources[SHARED_SOURCE], sources[SHADOW_VERTEX_SOURCE] };
            const char *shadowfragment[] = { vertexversion, defines, particledefines, sources[SHARED_SOURCE], sources[SHADOW_FRAGMENT_SOURCE] };
            programs.shadowprogram =
                compilerawgraphicsprogram("gpuparticle_optical_depth", shadowvertex, sizeof(shadowvertex) / sizeof(shadowvertex[0]),
                                          shadowfragment, sizeof(shadowfragment) / sizeof(shadowfragment[0]));
            const char *maskvertex[] = { vertexversion, sources[SHADOW_MASK_VERTEX_SOURCE] };
            const char *maskfragment[] = { vertexversion, sources[SHADOW_MASK_FRAGMENT_SOURCE] };
            programs.shadowmaskprogram = compilerawgraphicsprogram("gpuparticle_shadow_masks", maskvertex, 2, maskfragment, 2);
            if(!programs.shadowprogram || !programs.shadowmaskprogram) return false;
            programs.uniforms.transparency = glGetUniformLocation_(programs.drawprogram, "particleTransparency");
            programs.uniforms.sceneviewscale = glGetUniformLocation_(programs.drawprogram, "particleSceneViewScale");
            programs.uniforms.oitdepth = glGetUniformLocation_(programs.drawprogram, "particleOitDepth");
            if(programs.uniforms.transparency >= 0 && programs.uniforms.sceneviewscale >= 0 && programs.uniforms.oitdepth >= 0 &&
               sources[SCENE_DEPTH_SOURCE] && sources[DEPTH_REDUCE_SOURCE] && sources[COMPOSITION_SOURCE])
            {
                const char *reduction[] = { vertexversion, sources[SCENE_DEPTH_SOURCE], sources[DEPTH_REDUCE_SOURCE] };
                programs.depthreduceprogram = compilerawgraphicsprogram("gpuparticle_depth_reduce", maskvertex, 2, reduction, 3);
                const char *fardepth[] = { vertexversion, "#define PARTICLE_FILL_FAR_DEPTH\n", sources[SCENE_DEPTH_SOURCE],
                                           sources[DEPTH_REDUCE_SOURCE] };
                programs.fardepthprogram = compilerawgraphicsprogram("gpuparticle_far_depth", maskvertex, 2, fardepth, 4);
                if(programs.fardepthprogram && glGetUniformLocation_(programs.fardepthprogram, "particleThreshold") < 0)
                {
                    glDeleteProgram_(programs.fardepthprogram);
                    programs.fardepthprogram = 0;
                }
                static const char * const names[] =
                {
                    "gpuparticle_compose", "gpuparticle_compose_ms", "gpuparticle_compose_scaled", "gpuparticle_compose_scaled_ms"
                };
                loopi(4)
                {
                    const char *composition[] = { vertexversion, i & PARTICLE_COMPOSE_MS ? "#define PARTICLE_COMPOSE_MS\n" : "",
                                                  i & PARTICLE_COMPOSE_REDUCED ? "#define PARTICLE_COMPOSE_REDUCED\n" : "",
                                                  sources[SCENE_DEPTH_SOURCE], sources[COMPOSITION_SOURCE] };
                    programs.compositionprogram[i] = compilerawgraphicsprogram(names[i], maskvertex, 2, composition, 5);
                }
                loopi(2)
                {
                    const char *merge[] = { vertexversion, i ? "#define PARTICLE_COMPOSE_MS\n" : "",
                                            "#define PARTICLE_COMPOSE_REDUCED\n#define PARTICLE_COMPOSE_MERGE\n",
                                            sources[SCENE_DEPTH_SOURCE], sources[COMPOSITION_SOURCE] };
                    programs.weightedmergeprogram[i] =
                        compilerawgraphicsprogram(i ? "gpuparticle_merge_weighted_ms" : "gpuparticle_merge_weighted", maskvertex, 2, merge, 5);
                }
            }

            if(sources[DISTORTION_FRAGMENT_SOURCE] && sources[DISTORTION_RECONSTRUCT_SOURCE] && sources[DISTORTION_RESOLVE_SOURCE] &&
               sources[SCENE_DEPTH_SOURCE])
            {
                const char *distortiondefines = "#define PARTICLE_DEFORMATION_PASS\n#define PARTICLE_DISTORTION_PASS\n";
                const char *distortionvertex[] = { vertexversion, defines, distortiondefines, sources[SHARED_SOURCE], sources[VERTEX_SOURCE] };
                const char *distortionfragment[] = { vertexversion, defines, distortiondefines, sources[SHARED_SOURCE],
                                                    sources[SCENE_DEPTH_SOURCE], sources[DISTORTION_FRAGMENT_SOURCE] };
                programs.distortiondraw = compilerawgraphicsprogram("gpuparticle_distortion_draw", distortionvertex, 5, distortionfragment, 6);
                if(programs.distortiondraw)
                    programs.distortionisolation = glGetUniformLocation_(programs.distortiondraw, "particleProfileIsolation");
                const char *reconstruct[] = { vertexversion, sources[SCENE_DEPTH_SOURCE], sources[DISTORTION_RECONSTRUCT_SOURCE] };
                programs.distortionreconstruct = compilerawgraphicsprogram("gpuparticle_distortion_reconstruct", maskvertex, 2, reconstruct, 3);
                loopi(2)
                {
                    const char *resolve[] = { vertexversion, i ? "#define PARTICLE_DISTORTION_MS\n" : "", sources[DISTORTION_RESOLVE_SOURCE] };
                    programs.distortionresolve[i] = compilerawgraphicsprogram(i ? "gpuparticle_distortion_resolve_ms" :
                        "gpuparticle_distortion_resolve", maskvertex, 2, resolve, 3);
                }
            }

            const struct
            {
                GLuint program;
                const char *name;
                GLint &location;
            } parameters[] =
            {
                { programs.kernels[INITIALIZE], "poolCapacity", programs.uniforms.poolcapacity },
                { programs.kernels[SPAWN], "aliveSide", programs.uniforms.spawnside },
                { programs.kernels[SPAWN], "requestCount", programs.uniforms.requestcount },
                { programs.kernels[SPAWN], "requestedParticles", programs.uniforms.requestedparticles },
                { programs.kernels[PREPARE], "aliveSide", programs.uniforms.prepareside },
                { programs.kernels[PREPARE], "maxDispatchGroups", programs.uniforms.maxdispatchgroups },
                { programs.kernels[SIMULATE], "aliveSide", programs.uniforms.simulateside },
                { programs.kernels[SIMULATE], "deltaTime", programs.uniforms.deltatime },
                { programs.kernels[SIMULATE], "particleDeformationSettings", programs.deformationsimulate },
                { programs.kernels[SHADOW_CULL], "particleDeformationSettings", programs.deformationcull },
                { programs.shadowprogram, "particleDeformationSettings", programs.deformationshadow },
                { programs.shadowprogram, "particleDeformationWind", programs.shadowdeformationwind },
                { programs.shadowprogram, "particleShadowMasksAvailable", programs.shadowmasksavailable },
                { programs.kernels[SIMULATE], "sortCamera", programs.uniforms.sortcamera },
                { programs.kernels[SIMULATE], "sortDirection", programs.uniforms.sortdirection },
                { programs.kernels[SIMULATE], "cameraFrustum", programs.uniforms.camerafrustum },
                { programs.kernels[SIMULATE], "collisionViewProjection", programs.uniforms.collisionview },
                { programs.kernels[SIMULATE], "collisionWorld", programs.uniforms.collisionworld },
                { programs.kernels[SIMULATE], "collisionViewport", programs.uniforms.collisionviewport },
                { programs.kernels[SIMULATE], "collisionDepthScale", programs.uniforms.collisiondepthscale },
                { programs.kernels[SIMULATE], "collisionDepthMode", programs.uniforms.collisiondepthmode },
                { programs.kernels[SIMULATE], "rtSceneBase", programs.uniforms.collisionscenebase },
                { programs.kernels[DRAW_COMMANDS], "legacyLimit", programs.uniforms.legacylimit },
                { programs.kernels[DRAW_COMMANDS], "fewLimit", programs.uniforms.fewlimit },
                { programs.kernels[DRAW_COMMANDS], "sortBatches", programs.uniforms.sortbatches },
                { programs.kernels[DRAW_COMMANDS], "distortionBatches", programs.uniforms.distortionbatches },
                { programs.kernels[SCATTER], "aliveSide", programs.uniforms.scatterSide },
                { programs.kernels[SORT], "sortStage", programs.uniforms.sortstage },
                { programs.drawprogram, "particleViewProjection", programs.uniforms.viewprojection },
                { programs.drawprogram, "particleDeformationSettings", programs.deformationdraw },
                { programs.drawprogram, "particleDeformationWind", programs.drawdeformationwind },
                { programs.drawprogram, "particleShadowMasksAvailable", programs.drawshadowmasks },
                { programs.drawprogram, "particleRight", programs.uniforms.right },
                { programs.drawprogram, "particleUp", programs.uniforms.up },
                { programs.drawprogram, "particleLdrScale", programs.uniforms.ldrscale },
                { programs.drawprogram, "particleBrightness", programs.uniforms.brightness },
                { programs.drawprogram, "particleLightingMode", programs.uniforms.lightingmode },
                { programs.drawprogram, "particleLightingQuality", programs.uniforms.lightingquality },
                { programs.drawprogram, "particleLightingBlendRange", programs.uniforms.lightingblendrange },
                { programs.drawprogram, "particleViewport", programs.uniforms.viewport },
                { programs.drawprogram, "sunlightcolor", programs.uniforms.suncolor },
                { programs.drawprogram, "particleBatch", programs.uniforms.batch },
                { programs.drawprogram, "particleCamera", programs.uniforms.camera },
                { programs.drawprogram, "particleFog", programs.uniforms.fogcolor },
                { programs.drawprogram, "fogDensity", programs.uniforms.fogdensity },
                { programs.drawprogram, "radialFogScale", programs.uniforms.radialfog },
                { programs.drawprogram, "depthProjection", programs.uniforms.depthprojection },
                { programs.drawprogram, "depthScale", programs.uniforms.depthscale },
                { programs.drawprogram, "depthFormat", programs.uniforms.depthformat },
                { programs.drawprogram, "multisampleDepth", programs.uniforms.multisample },
                { programs.drawprogram, "particleSoft", programs.uniforms.soft },
                { programs.drawprogram, "particleAlphaThreshold", programs.uniforms.alphathreshold }
            };
            for(const auto &parameter : parameters)
            {
                parameter.location = glGetUniformLocation_(parameter.program, parameter.name);
                if(parameter.location >= 0) continue;
                conoutf(CON_ERROR, "[GPU Particles] Missing shader uniform %s", parameter.name);
                return false;
            }
            return true;
        }

        GLuint detail::compileprofilecensus()
        {
            if(!sources[PROFILE_CENSUS_SOURCE]) loaddiagnosticsources("gpuparticleprofilecensusshader");
            if(!sources[PROFILE_CENSUS_SOURCE]) return 0;
            const char *version = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_compute_shader : require\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            char layout[256];
            formatstring(layout, "#define GPU_PARTICLE_WORKGROUP_SIZE %d\n#define BATCH_COUNT %d\n#define DEPTH_BINS %d\n"
                                 "#define CURVE_SAMPLES %d\n#define COLLISION_EVENT_CAPACITY %d\n"
                                 "#define LEGACY_STREAK %du\n#define LEGACY_ICON %du\n#define LEGACY_ICON_GREY %du\n#define LEGACY_MUZZLE_HAZE %du\n",
                         poolworkgroupsize(), END_BATCHES, DEPTH_BINS, CURVE_SAMPLES, MAX_COLLISION_EVENTS, PART_STREAK,
                         PART_HUD_ICON, PART_HUD_ICON_GREY, PART_HAZE_MUZZLE_FLASH);
            const char *parts[] = { version, layout, sources[SHARED_SOURCE], sources[PROFILE_CENSUS_SOURCE] };
            return compilecomputeprogram("gpuparticle_profile_census", parts, sizeof(parts)/sizeof(parts[0]));
        }

        void detail::releaseprograms()
        {
            loopi(NUM_KERNELS)
            {
                if(programs.kernels[i]) glDeleteProgram_(programs.kernels[i]);
                programs.kernels[i] = 0;
            }
            if(programs.drawprogram) glDeleteProgram_(programs.drawprogram);
            if(programs.debugprogram) glDeleteProgram_(programs.debugprogram);
            if(programs.shadowprogram) glDeleteProgram_(programs.shadowprogram);
            if(programs.shadowdebugprogram) glDeleteProgram_(programs.shadowdebugprogram);
            if(programs.shadowmaskprogram) glDeleteProgram_(programs.shadowmaskprogram);
            if(programs.depthreduceprogram) glDeleteProgram_(programs.depthreduceprogram);
            if(programs.fardepthprogram) glDeleteProgram_(programs.fardepthprogram);
            programs.depthreduceprogram = programs.fardepthprogram = 0;
            for(GLuint &program : programs.compositionprogram)
            {
                if(program) glDeleteProgram_(program);
                program = 0;
            }
            for(GLuint &program : programs.weightedmergeprogram)
            {
                if(program) glDeleteProgram_(program);
                program = 0;
            }
            if(programs.distortiondraw) glDeleteProgram_(programs.distortiondraw);
            if(programs.distortionreconstruct) glDeleteProgram_(programs.distortionreconstruct);
            programs.distortiondraw = programs.distortionreconstruct = 0;
            for(GLuint &program : programs.distortionresolve)
            {
                if(program) glDeleteProgram_(program);
                program = 0;
            }
            programs.shadowprogram = programs.shadowdebugprogram = programs.shadowmaskprogram = 0;
            programs.drawprogram = programs.debugprogram = 0;
            collisiondebugattempted = shadowdebugattempted = false;
        }

        void detail::releaseshadersources()
        {
            loopi(NUM_SOURCES) { DELETEA(sources[i]); }
        }
    }
}
