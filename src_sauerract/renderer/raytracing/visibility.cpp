#include "../../engine/engine.h"
#include "raytracing.h"
#include "../lighting/lighting.h"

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
                uint localevaluated, localrejected, spotdistancerejected, spotconerejected, invalidsamples, untracedsamples;
                uint localcandidates, localrangerejected;
            };

            GLuint counters;
            struct FailedShaders
            {
                DirectLayout layout;
                unsigned int variants[2][10][42][raytracing::MATERIAL_TEXTURE_UNITS + 1];
            } failedshaders[CAPTURE_COUNT];
            bool reportedopaque;

            void releasecounters()
            {
                if(counters) glDeleteBuffers_(1, &counters);
                counters = 0;
            }

            Shader *loadvisibilityshader(const DirectLayout &layout, int flavor, int mode, int sundebug, int localdebug,
                                         bool hmmreceiver, int coverageSlots, bool skydebug, bool &pending)
            {
                FailedShaders &failures = failedshaders[layout.capture];
                if(!(failures.layout == layout))
                {
                    failures.layout = layout;
                    memset(failures.variants, 0, sizeof(failures.variants));
                }
                const int variant = flavor + 5*mode + 20*int(skydebug);
                unsigned int &failed = failures.variants[hmmreceiver][sundebug][localdebug + 10][coverageSlots];
                if(failed & (1u << variant)) return nullptr;
                const int pass = skydebug || mode || sundebug || localdebug ? 0 : layout.traceshaderpass();
                const int indirect = (pass == 6 || pass == 9 || (pass == 8 && layout.mode == RESOLVE)) ? layout.indirect : 0;
                defformatstring(name, "lightingvisibility_%d_%d_%d_%d_%d_%d_%d_%d_%d%s%s%s", layout.mode, layout.depthformat,
                                int(layout.packednormal), variant, sundebug, coverageSlots, localdebug, pass, int(layout.bluenoise),
                                hmmreceiver ? "_hmm" : "", indirect == 2 ? "_probes" : indirect ? "_baked" : "",
                                layout.rasterparity ? "_parity" : "");
                Shader *shader = queueshader(name, pending, "physicallightshader %s %d %d %d %d %d %d %d %d %d %d %d %d %d %d", name, layout.mode,
                                             int(layout.packednormal), flavor, mode <= 2 ? mode : 0, sundebug, int(mode != 0),
                                             int(hmmreceiver), coverageSlots, localdebug, int(skydebug), pass, int(layout.bluenoise), indirect,
                                             int(layout.rasterparity));
                if(!shader && !pending) failed |= 1u << variant;
                return shader;
            }
        }

        VARF(lightingvisibilitydebug, 0, 0, 7, releasecounters());

        bool visibilitydiagnosticsrequested()
        {
            return lightingvisibilitydebug || lightingsundebug || lightingpointdebug || lightingspotdebug || lightingareadebug;
        }

        void updatevisibility(bool enabled)
        {
            raytracing::require(raytracing::LIGHT_VISIBILITY, enabled);
        }

        void cleanupvisibility()
        {
            updatevisibility(false);
            releasecounters();
            for(FailedShaders &failures : failedshaders) memset(failures.variants, 0, sizeof(failures.variants));
            reportedopaque = false;
        }

        ICOMMAND(lightingvisibilityreport, "", (),
        {
            if(!counters)
            {
                conoutf("Use lightingareadebug 9, lightingspotdebug 9, lightingpointdebug 9, lightingsundebug 6 or 9, "
                        "or lightingvisibilitydebug 4 or 7.");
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
            if(!lightingsundebug && !lightingvisibilitydebug && (lightingareadebug == 9 || lightingspotdebug == 9 || lightingpointdebug == 9))
                conoutf("Local light tile candidate visits: %u (%u selected-light range rejections).", totals.localcandidates,
                        totals.localrangerejected + totals.spotdistancerejected);
            if(lightingareadebug == 9 && !lightingsundebug && !lightingvisibilitydebug)
                conoutf("Area Lights: %u evaluated, %u rejected, %u rays, %u visible (%u untraced), %u occluded, %u invalid samples",
                        totals.localevaluated, totals.localrejected, totals.queries, totals.visible + totals.untracedsamples,
                        totals.untracedsamples, totals.occluded, totals.invalidsamples);
            else if(lightingspotdebug == 9 && !lightingareadebug && !lightingsundebug && !lightingvisibilitydebug)
                conoutf("Spotlights: %u evaluated, %u rejected (%u distance, %u cone), %u rays, %u visible, %u occluded",
                        totals.localevaluated, totals.localrejected, totals.spotdistancerejected, totals.spotconerejected,
                        totals.queries, totals.visible, totals.occluded);
            else if(lightingpointdebug == 9)
                conoutf("Point Lights: %u evaluated, %u rejected, %u rays, %u visible, %u occluded",
                        totals.localevaluated, totals.localrejected, totals.queries, totals.visible, totals.occluded);
        });

        VisibilityShader preparevisibilityshader(const DirectLayout &layout, bool hmmreceiver, bool diagnostics, bool skydebug)
        {
            VisibilityShader selection;
            const int sundebug = diagnostics ? lightingsundebug : 0;
            const int mode = diagnostics && !sundebug ? lightingvisibilitydebug : 0;
            const int localdebug = diagnostics && !sundebug && !mode ?
                                   (lightingareadebug ? 20 + lightingareadebug : lightingspotdebug ? -lightingspotdebug : lightingpointdebug) : 0;
            if((diagnostics && !mode && !sundebug && !localdebug) || !raytracing::prepare()) return selection;
            const bool statistics = mode == 4 || mode == 7 || sundebug == 6 || sundebug == 9 || abs(localdebug)%20 == 9;
            if(statistics && (!glGetBufferSubData_ || !glMemoryBarrier_)) return selection;

            GLint blocks, units, combined;
            const int sky = int(skydebug);
            const int skyTextures = sky*2;
            glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
            if(blocks < 5 + int(statistics) + sky) return selection;
            glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
            glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined);
            hmmreceiver = hmmreceiver && !mode;
            int coverage = blocks >= 6 + int(statistics) + sky ? raytracing::preparevisibilitycoverage() : -1;
            // Compile only the texture cases this scene can reach. Opaque-only scenes need no coverage samplers.
            const int coverageSlots = coverage <= 0 ? 0 : coverage <= 4 ? 4 : coverage <= 8 ? 8 : raytracing::MATERIAL_TEXTURE_UNITS;
            const bool composes = layout.capture == NO_CAPTURE || layout.capture == REDUCED_COMPOSE ||
                                  (layout.capture == TEMPORAL_CAPTURE && layout.mode == RESOLVE);
            const bool composition = !diagnostics && !skydebug && composes;
            const int extra = int(layout.bluenoise) + (composition ? OPAQUE_COMPOSITE_TEXTURES + layout.indirect : 0);
            const int resolvetextures = !diagnostics && !skydebug &&
                                        (layout.capture == TEMPORAL_CAPTURE || layout.capture == REDUCED_COMPOSE) ? 1 : 0;
            const int required = 3 + int(hmmreceiver) + skyTextures + extra + resolvetextures;
            if(units < required || (composition && combined < RADIANCE_HINT_UNIT + RADIANCE_HINT_TEXTURES)) return selection;
            if(units < coverageSlots + required ||
               combined < int(coverageunit) + coverageSlots + (sky ? 3 : resolvetextures ? 4 : layout.bluenoise ? 2 : 0))
                coverage = -1;
            const int shaderMode = min(mode, 3);
            Shader *shader = nullptr;
            bool pending = false;
            if(coverage >= 0)
                shader = loadvisibilityshader(layout, statistics || skydebug ? 4 : 2, shaderMode, sundebug, localdebug,
                                              hmmreceiver, coverageSlots, skydebug, pending);
            if(!pending && !shader)
            {
                coverage = -1;
                shader = loadvisibilityshader(layout, statistics || skydebug ? 3 : 1, shaderMode, sundebug, localdebug,
                                              hmmreceiver, 0, skydebug, pending);
            }
            return { shader, coverage, mode, sundebug, localdebug, statistics, skydebug, pending,
                     int(coverageunit) + (coverage >= 0 ? coverageSlots : 0) };
        }

        VisibilityBindings::VisibilityBindings(const VisibilityShader &selection)
            : shader(selection.shader), mode(selection.mode), sundebug(selection.sundebug), localdebug(selection.localdebug),
              coveragecount(selection.coverage), statistics(selection.statistics)
        {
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
            if(coveragecount < 0 && !reportedopaque)
            {
                conoutf("Lighting visibility is using geometry-only queries. Cutouts are treated as solid.");
                reportedopaque = true;
            }
            loopi(4)
            {
                if((i == 2 && coveragecount < 0) || (i == 3 && !statistics)) continue;
                Binding &binding = buffers[i];
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, bindingindices[i], &binding.name);
                binding.offset = binding.size = 0;
                if(binding.name)
                {
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, bindingindices[i], &binding.offset);
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, bindingindices[i], &binding.size);
                }
            }
            glGetIntegerv(GL_ACTIVE_TEXTURE, &activeunit);
            loopi(coveragecount)
            {
                glActiveTexture_(GL_TEXTURE0 + coverageunit + i);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures[i]);
                if(glBindSampler_) glGetIntegeri_v_(GL_SAMPLER_BINDING, coverageunit + i, &samplers[i]);
            }
            glActiveTexture_(activeunit);
        }

        VisibilityBindings::~VisibilityBindings()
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
            glActiveTexture_(activeunit);
        }

        void VisibilityBindings::bind(const Shader &active) const
        {
            if(!shader) return;
            const GLuint program = active.program;
            raytracing::bindscene(glGetUniformLocation_(program, "rtSceneBase"));
            if(coveragecount >= 0)
            {
                raytracing::bindvisibilitycoverage(program, coverageunit);
                glActiveTexture_(GL_TEXTURE0);
            }
            if(statistics) glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, counterbinding, counters);
            LOCALPARAMI(physicalVisibilityDebug, mode);
        }
    }
}
