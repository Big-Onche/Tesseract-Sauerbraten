#include "../../engine/engine.h"
#include "../raytracing/raytracing.h"
#include "lighting.h"

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            constexpr GLuint coverageunit = 5, counterbinding = 7;
            constexpr GLuint bindingindices[] = { raytracing::NODE_BINDING, raytracing::TRIANGLE_BINDING, raytracing::MATERIAL_BINDING,
                                                   counterbinding };

            struct VisibilityCounters
            {
                uint generated, rejected, queries, occluded, visible, statics, dynamics, nodes, triangles, mismatches;
            };

            GLuint counters;
            DirectLayout failedlayout;
            unsigned int failedvariants;
            bool reportedopaque;

            void releasecounters()
            {
                if(counters) glDeleteBuffers_(1, &counters);
                counters = 0;
            }

            Shader *loadvisibilitydebug(const DirectLayout &layout, int flavor, int mode)
            {
                if(!(failedlayout == layout))
                {
                    failedlayout = layout;
                    failedvariants = 0;
                }
                const int variant = flavor + 4*mode;
                if(failedvariants & (1u << variant)) return nullptr;
                defformatstring(name, "lightingvisibility_%d_%d_%d_%d", layout.mode, layout.depthformat, int(layout.packednormal), variant);
                Shader *shader = generateshader(name, "physicallightshader %s %d %d %d %d", name, layout.mode,
                                                int(layout.packednormal), flavor, mode);
                if(shader && shader != nullshader) return shader;
                failedvariants |= 1u << variant;
                return nullptr;
            }
        }

        VARF(lightingvisibilitydebug, 0, 0, 7, releasecounters());

        void updatevisibility(bool enabled)
        {
            raytracing::require(raytracing::LIGHT_VISIBILITY, enabled && lightingvisibilitydebug != 0);
        }

        void cleanupvisibility()
        {
            updatevisibility(false);
            releasecounters();
            failedvariants = 0;
            reportedopaque = false;
        }

        ICOMMAND(lightingvisibilityreport, "", (),
        {
            if(!counters)
            {
                conoutf("No visibility counters available. Enable Physical lighting and visibility debug mode 4 or 7.");
                return;
            }
            GLint previous;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
            glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
            glBindBuffer_(GL_COPY_READ_BUFFER, counters);
            VisibilityCounters totals = {};
            glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, sizeof(totals), &totals);
            glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(previous));
            const double n = max(1u, totals.queries);
            conoutf("Lighting visibility: %u generated, %u rejected, %u AnyHit, %u occluded, %u visible, %u static, %u dynamic",
                    totals.generated, totals.rejected, totals.queries, totals.occluded, totals.visible, totals.statics, totals.dynamics);
            conoutf("Lighting visibility: %.2f nodes/ray, %.2f triangles/ray, %.2f%% early termination, %u reference mismatches",
                    totals.nodes/n, totals.triangles/n, 100.0*totals.occluded/n, totals.mismatches);
        });

        VisibilityDebug::VisibilityDebug(const DirectLayout &layout)
        {
            mode = lightingvisibilitydebug;
            if(!mode || !raytracing::prepare()) return;
            statistics = mode == 4 || mode == 7;
            if(statistics && (!glGetBufferSubData_ || !glMemoryBarrier_)) return;

            GLint blocks, units, combined;
            glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
            if(blocks < 4 + int(statistics)) return;
            glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
            glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined);
            const bool coveragecapable = blocks >= 5 + int(statistics) && units >= coverageunits + 2 && combined >= int(coverageunit) + coverageunits;
            int coverage = coveragecapable ? raytracing::preparevisibilitycoverage() : -1;
            const int timedmode = mode <= 2 ? mode : 0;
            if(coverage >= 0) shader = loadvisibilitydebug(layout, statistics ? 4 : 2, timedmode);
            if(!shader)
            {
                coverage = -1;
                shader = loadvisibilitydebug(layout, statistics ? 3 : 1, timedmode);
            }
            if(!shader) return;

            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
            if(statistics)
            {
                if(!counters) glGenBuffers_(1, &counters);
                if(!counters)
                {
                    shader = nullptr;
                    return;
                }
                // Keep one draw's statistics so counts cannot accumulate across a long capture.
                const VisibilityCounters zero = {};
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, counters);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizeof(zero), &zero, GL_DYNAMIC_DRAW);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
            }
            coveragecount = coverage;
            if(coverage < 0 && !reportedopaque)
            {
                conoutf("Lighting visibility is using geometry-only queries. Cutouts are treated as solid.");
                reportedopaque = true;
            }
            loopi(4)
            {
                if((i == 2 && coverage < 0) || (i == 3 && !statistics)) continue;
                Binding &binding = buffers[i];
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, bindingindices[i], &binding.name);
                binding.offset = binding.size = 0;
                if(binding.name)
                {
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, bindingindices[i], &binding.offset);
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, bindingindices[i], &binding.size);
                }
            }
            loopi(coveragecount)
            {
                glActiveTexture_(GL_TEXTURE0 + coverageunit + i);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures[i]);
                if(glBindSampler_) glGetIntegeri_v_(GL_SAMPLER_BINDING, coverageunit + i, &samplers[i]);
            }
            glActiveTexture_(GL_TEXTURE0);
        }

        VisibilityDebug::~VisibilityDebug()
        {
            if(!shader) return;
            loopi(4)
            {
                if((i == 2 && coveragecount < 0) || (i == 3 && !statistics)) continue;
                const Binding &binding = buffers[i];
                if(binding.size)
                    glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, bindingindices[i], GLuint(binding.name), GLintptr(binding.offset),
                                       GLsizeiptr(binding.size));
                else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, bindingindices[i], GLuint(binding.name));
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
            loopi(coveragecount)
            {
                glActiveTexture_(GL_TEXTURE0 + coverageunit + i);
                glBindTexture(GL_TEXTURE_2D, GLuint(textures[i]));
                if(glBindSampler_) glBindSampler_(coverageunit + i, GLuint(samplers[i]));
            }
            glActiveTexture_(GL_TEXTURE0);
        }

        void VisibilityDebug::bind() const
        {
            if(!shader) return;
            const GLuint program = shader->program;
            raytracing::bindscene(glGetUniformLocation_(program, "rtSceneBase"));
            if(coveragecount >= 0) raytracing::bindvisibilitycoverage(program, coverageunit);
            if(statistics) glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, counterbinding, counters);
            LOCALPARAMI(physicalVisibilityDebug, mode);
        }
    }
}
