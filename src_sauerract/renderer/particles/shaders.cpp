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
            "vertex", "fragment", "collisiondebugvertex", "collisiondebugfragment", "lighting", "shadowvertex", "shadowfragment",
            "shadowdebugvertex", "shadowdebugfragment", "shadowmaskvertex", "shadowmaskfragment"
        };

        enum { SHARED_SOURCE = 0, FIRST_KERNEL_SOURCE, VERTEX_SOURCE = FIRST_KERNEL_SOURCE + NUM_KERNELS, FRAGMENT_SOURCE,
               DEBUG_VERTEX_SOURCE, DEBUG_FRAGMENT_SOURCE, LIGHTING_SOURCE, SHADOW_VERTEX_SOURCE, SHADOW_FRAGMENT_SOURCE,
               SHADOW_DEBUG_VERTEX_SOURCE, SHADOW_DEBUG_FRAGMENT_SOURCE, SHADOW_MASK_VERTEX_SOURCE, SHADOW_MASK_FRAGMENT_SOURCE, NUM_SOURCES };
        static_assert(sizeof(sourcenames) / sizeof(sourcenames[0]) == NUM_SOURCES, "Invalid particle shader stage list");
        static char *sources[NUM_SOURCES] = {};

        static ShaderPrograms programs = {};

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
                if(shadersloaded() && gpuparticles) reinitialize();
                return;
            }
            conoutf(CON_WARN, "[GPU Particles] Unknown shader stage %s", name);
        }

        bool detail::compileprograms()
        {
            loopi(NUM_SOURCES) if(!sources[i] || !sources[i][0])
            {
                conoutf(CON_ERROR, "[GPU Particles] Missing shader stage %s", sourcenames[i]);
                return false;
            }

            const char *computeversion = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_compute_shader : require\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            char defines[512];
            formatstring(defines, "#define GPU_PARTICLE_WORKGROUP_SIZE %d\n#define BATCH_COUNT %d\n#define DEPTH_BINS %d\n"
                                  "#define CURVE_SAMPLES %d\n#define LEGACY_STREAK %du\n#define LEGACY_ICON %du\n#define LEGACY_ICON_GREY %du\n"
                                  "#define LEGACY_BATCHES %d\n#define LEGACY_FEW_MASK %uu\n#define COLLISION_EVENT_CAPACITY %d\n"
                                  "#define SORT_TILE %d\n#define SORT_FINAL_STAGE %d\n",
                         poolworkgroupsize(), END_BATCHES, DEPTH_BINS, CURVE_SAMPLES, PART_STREAK, PART_HUD_ICON, PART_HUD_ICON_GREY, LEGACY_BATCHES,
                         (7u << PART_FIREBALL1) | (1u << PART_HUD_ICON) | (1u << PART_HUD_ICON_GREY),
                         MAX_COLLISION_EVENTS, SORT_TILE, SORT_FINAL_STAGE);
            loopi(NUM_KERNELS)
            {
                if(i == SHADOW_FILTER && !glBindImageTexture_) continue;
                int source = FIRST_KERNEL_SOURCE + i;
                const char *worlddefines = i == SIMULATE && worldcollisionsavailable() ? "#define WORLD_COLLISION 1\n" : "";
                const char *parts[] = { computeversion, defines, worlddefines, sources[SHARED_SOURCE], sources[source] };
                programs.kernels[i] = compilecomputeprogram(sourcenames[source], parts, sizeof(parts) / sizeof(parts[0]));
                if(!programs.kernels[i]) return false;
            }

            const char *vertexversion = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            const char *particledefines = "#define PARTICLE_DEFORMATION_PASS\n#define PARTICLE_TEXTURE_SHADOWS\n";
            const char *vertex[] = { vertexversion, defines, particledefines, sources[SHARED_SOURCE], sources[LIGHTING_SOURCE],
                                     sources[VERTEX_SOURCE] };
            const char *fragment[] = { vertexversion, defines, particledefines, sources[SHARED_SOURCE], sources[LIGHTING_SOURCE],
                                       sources[FRAGMENT_SOURCE] };
            programs.drawprogram =
                compilerawgraphicsprogram("gpuparticle_billboards", vertex, sizeof(vertex) / sizeof(vertex[0]),
                                          fragment, sizeof(fragment) / sizeof(fragment[0]));
            if(!programs.drawprogram) return false;
            GLint previousprogram = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &previousprogram);
            glUseProgram_(programs.drawprogram);
            glUniform1i_(glGetUniformLocation_(programs.drawprogram, "tex12"), 12);
            glUniform1i_(glGetUniformLocation_(programs.drawprogram, "tex15"), 15);
            glUseProgram_(previousprogram);
            const char *debugvertex[] = { vertexversion, defines, sources[SHARED_SOURCE], sources[DEBUG_VERTEX_SOURCE] };
            const char *debugfragment[] = { fragment[0], sources[DEBUG_FRAGMENT_SOURCE] };
            programs.debugprogram =
                compilerawgraphicsprogram("gpuparticle_collision_debug", debugvertex, sizeof(debugvertex) / sizeof(debugvertex[0]),
                                          debugfragment, sizeof(debugfragment) / sizeof(debugfragment[0]));
            if(!programs.debugprogram) return false;
            const char *shadowvertex[] = { vertexversion, defines, particledefines, sources[SHARED_SOURCE], sources[SHADOW_VERTEX_SOURCE] };
            const char *shadowfragment[] = { vertexversion, defines, particledefines, sources[SHARED_SOURCE], sources[SHADOW_FRAGMENT_SOURCE] };
            programs.shadowprogram =
                compilerawgraphicsprogram("gpuparticle_optical_depth", shadowvertex, sizeof(shadowvertex) / sizeof(shadowvertex[0]),
                                          shadowfragment, sizeof(shadowfragment) / sizeof(shadowfragment[0]));
            const char *shadowdebugvertex[] = { vertexversion, sources[SHADOW_DEBUG_VERTEX_SOURCE] };
            const char *shadowdebugfragment[] = { vertexversion, sources[SHADOW_DEBUG_FRAGMENT_SOURCE] };
            programs.shadowdebugprogram = compilerawgraphicsprogram("gpuparticle_optical_debug", shadowdebugvertex, 2, shadowdebugfragment, 2);
            const char *maskvertex[] = { vertexversion, sources[SHADOW_MASK_VERTEX_SOURCE] };
            const char *maskfragment[] = { vertexversion, sources[SHADOW_MASK_FRAGMENT_SOURCE] };
            programs.shadowmaskprogram = compilerawgraphicsprogram("gpuparticle_shadow_masks", maskvertex, 2, maskfragment, 2);
            if(!programs.shadowprogram || !programs.shadowdebugprogram || !programs.shadowmaskprogram) return false;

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
                { programs.debugprogram, "debugViewProjection", programs.uniforms.debugview },
                { programs.debugprogram, "debugScale", programs.uniforms.debugscale },
                { programs.kernels[DRAW_COMMANDS], "legacyLimit", programs.uniforms.legacylimit },
                { programs.kernels[DRAW_COMMANDS], "fewLimit", programs.uniforms.fewlimit },
                { programs.kernels[DRAW_COMMANDS], "sortBatches", programs.uniforms.sortbatches },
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
                { programs.drawprogram, "particleSoft", programs.uniforms.soft }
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
            programs.shadowprogram = programs.shadowdebugprogram = programs.shadowmaskprogram = 0;
            programs.drawprogram = programs.debugprogram = 0;
        }

        void detail::releaseshadersources()
        {
            loopi(NUM_SOURCES) { DELETEA(sources[i]); }
        }
    }
}
