#include "../engine/engine.h"
#include "profiler.h"
#include "lighting/lighting.h"
#include "lighting/gi/gi.h"
#include "raytracing/raytracing.h"

#include <algorithm>
#include <bitset>

namespace renderer
{
    namespace profiling
    {
        namespace
        {
            enum { QUERY_FRAMES = 8, MAX_SCOPES = 128, MAX_HISTORY = 600, HISTORY_SLOTS = MAX_HISTORY + QUERY_FRAMES, HUD_INTERVAL = 200 };

            const char *const labels[] =
            {
                "World geometry / G-buffer", "Shadow maps", "Legacy direct / deferred lighting", "Physical opaque lighting",
                "Physical light collection (CPU)", "Physical light upload submission (CPU)", "Physical light upload (GPU)",
                "Sky / atmosphere", "Radiance hints",
                "Ambient occlusion", "Volumetric clouds", "Volumetric lighting", "Water", "GPU particles", "Decals",
                "Transparency", "Grass", "Lens flares", "Post-processing",
                "Ray tracing upload", "Ray tracing pack and upload submission (CPU)", "Ray tracing surface queries", "Particles with ray queries",
                "Reflection trace + shading", "Reflection trace", "Reflection hit shading", "Checkerboard reconstruction",
                "Reflection total (standard, temporal off)", "Reflection total (checkerboard, temporal off)",
                "Reflection temporal accumulation", "Reflection total (standard, temporal on)", "Reflection total (checkerboard, temporal on)",
                "Reflection geometry trace", "Reflection geometry trace (static)", "Reflection geometry trace (dynamic)",
                "Reflection SSR + classification", "Reflection RT fallback", "Reflection SSR + RT tracing",
                "Static BVH update (CPU)", "Instanced BLAS update (CPU)", "TLAS update (CPU)",
                "Static BVH nodes / ray", "TLAS + BLAS nodes / ray", "AABB tests / ray", "Triangle tests / ray", "BLAS entries / ray",
                "SSR attempted rays", "SSR successful intersections", "SSR success rate", "SSR taps / attempted ray",
                "RT fallback rays", "Fallback mask VRAM", "Fallback ray storage VRAM",
                "RT reflection total", "Water reflections", "Glass reflections", "Transparent reflection preparation",
                "Reflection spatial upscaling", "Transparent reflection VRAM",
                "Water SSR success rate", "Glass SSR success rate", "Water RT fallback rays", "Glass RT fallback rays",
                "Lighting visibility AnyHit diagnostic", "Lighting visibility ClosestHit diagnostic",
                "Legacy CSM", "Legacy Point Shadows (cubemaps)", "Legacy local shadows (points and spots)", "Legacy Spot Shadows",
                "Physical signal capture", "Physical signal debug display", "Physical lighting diagnostic",
                "Sky Distribution Build (CPU)", "Sky Resource Updates (CPU)", "Legacy Sky AO Update (CPU)",
                "Native physical lighting capture", "Native lighting temporal reconstruction", "Native lighting variance estimation",
                "Lighting HDR composition",
                "Direct lighting spatial (step 1)", "Direct lighting spatial (step 2)", "Direct lighting spatial (step 4)",
                "Direct lighting spatial (step 8)", "Direct lighting spatial (step 16)", "Direct lighting spatial (step 32)",
                "Sky lighting spatial (step 1)", "Sky lighting spatial (step 2)", "Sky lighting spatial (step 4)",
                "Sky lighting spatial (step 8)", "Sky lighting spatial (step 16)", "Sky lighting spatial (step 32)",
                "Reduced direct diffuse sampling + trace", "Reduced sky diffuse sampling + trace", "Native direct delta + specular capture",
                "Direct lighting reduced temporal", "Sky lighting reduced temporal",
                "Direct lighting reduced variance", "Sky lighting reduced variance",
                "Probe: native direct diffuse sampling + trace", "Probe: native direct specular sampling + trace",
                "Probe: native sky diffuse sampling + trace", "Probe: direct reduced geometry gathers", "Probe: sky reduced geometry gathers",
                "Reduced direct shared sampling + trace", "Probe: reduced direct diffuse sampling + trace",
                "Probe: reduced direct specular sampling + trace", "Native direct material shading",
                "Lighting geometry-guided upsampling + HDR composition",
                "Direct checkerboard diffuse trace", "Sky checkerboard diffuse trace",
                "Direct checkerboard reconstruction", "Sky checkerboard reconstruction",
                "Native direct specular capture", "Native direct specular + sky capture",
                "Direct checkerboard shared sampling + trace", "Native direct material shading + sky capture",
                "Probe: checkerboard native specular fallback",
                "GI path tracing", "GI progressive accumulation", "GI adaptive accumulation", "GI geometry-guided upsampling",
                "GI native material composition",
                "GI temporal reconstruction", "GI post-target preview trace", "GI atmosphere distribution build (GPU)",
                "GI emissive candidate collection (CPU)", "GI emissive distribution build (GPU)",
                "GI comparison full trace", "GI comparison environment without visibility", "GI comparison emissive without visibility",
                "GI comparison without environment NEE", "GI comparison without emissive NEE",
                "GI SVGF variance", "GI a-trous step 1", "GI a-trous step 2", "GI a-trous step 4", "GI a-trous step 8",
                "GI a-trous step 16", "GI a-trous step 32", "GI spatial filtering (sum)", "GI reconstruction (sum)",
                "GI packed path tracing", "GI checkerboard reconstruction", "GI GPU workload (sum)",
                "GI world-space trace and accumulation", "GI world-space display", "GI world-space atmosphere distribution (GPU)",
                "GI world-space emitter candidates (CPU)", "GI world-space emitter distribution (GPU)",
                "Lightmap authored surfaces (CPU)", "Lightmap UV generation (CPU)", "Lightmap atlas packing (CPU)", "Lightmap UV rasterization (CPU)",
                "Lightmap resource preparation (CPU)", "Lightmap resource allocation/upload (GPU)",
                "Lightmap debug submission (CPU)", "Lightmap debug rendering (GPU)",
                "Sky bake receiver reconstruction (CPU)", "Sky bake ray tracing", "Sky bake accumulation", "Sky bake adaptive convergence",
                "Sky bake atlas update", "Sky bake chart padding", "Sky bake atmosphere distribution", "Sky bake GPU workload (sum)",
                "GI bake receiver reconstruction (CPU)", "GI bake multibounce integration", "GI bake accumulation", "GI bake convergence",
                "GI bake atlas update", "GI bake chart padding", "GI bake atmosphere distribution",
                "GI bake emitter candidates (CPU)", "GI bake emitter distribution", "GI bake GPU workload (sum)",
                "Baked probe placement (CPU)", "Baked probe lightmap staging", "Baked probe tracing and SH accumulation", "Baked probe lookup",
                "Visible lightmap identification and deduplication", "Visible lightmap eligibility", "Visible lightmap compaction",
                "On-demand Sky Lighting trace", "On-demand multibounce GI trace", "On-demand accumulation", "On-demand atlas updates",
                "On-demand lightmap filtering", "On-demand receiver and counter staging", "On-demand sky distribution",
                "On-demand emitter distribution", "On-demand lighting total",
                "Baked GI / sky atlas draw", "Ray-traced shadows (total)", "Baked GI / sky atlas (total)", "Probes (total)",
                "Physical local light depth refinement", "Physical filter guide preparation"
            };
            static_assert(sizeof(labels)/sizeof(labels[0]) == FRAME, "Invalid render profiler passes");
            using PassSet = std::bitset<PASS_COUNT>;

            PassSet passrange(Pass first, Pass last)
            {
                PassSet passes;
                for(int i = first; i <= last; ++i) passes.set(i);
                return passes;
            }

            const PassSet skybakepasses = passrange(SKYBAKE_TRACE, SKYBAKE_ENVIRONMENT);
            const PassSet gibakepasses = passrange(GIBAKE_TRACE, GIBAKE_EMITTER).reset(GIBAKE_EMITTER_CANDIDATES);
            const PassSet ondemandpasses = passrange(LIGHTMAP_VISIBLE, LIGHTMAP_VISIBLE_EMITTER);
            const PassSet bakedatlaspasses = (skybakepasses | gibakepasses | ondemandpasses).set(LIGHTMAP_ATLAS_DRAW);
            const PassSet probepasses = passrange(PROBE_ATLAS_COPY, PROBE_LOOKUP);

            struct QueryFrame
            {
                GLuint queries[2*MAX_SCOPES];
                Pass passes[MAX_SCOPES];
                LegacyResult legacyresults[MAX_SCOPES];
                unsigned int number;
                PassSet incomplete;
                int used, allocated;
            };

            struct Sample
            {
                unsigned int number;
                PassSet valid;
                float ms[PASS_COUNT];
            };

            struct Summary
            {
                float average, p95, p99;
                int count;
            };

            QueryFrame queries[QUERY_FRAMES];
            Sample history[HISTORY_SLOTS];
            Summary summaries[PASS_COUNT];
            QueryFrame *recording;
            unsigned int serial, latestframe, reflectionstart;
            unsigned long long lastreflectionsettings;
            bool reflectionsettingsvalid;
            PassSet activepasses, visiblepasses;
            int head, pending, lastrefresh, displayedwindow, reflectionwidth, reflectionheight;
            int reflectionviewwidth, reflectionviewheight;
            float framems = -1;
            bool timestampchecked, timestamps, dirty;

            void poll()
            {
                while(pending)
                {
                    QueryFrame &frame = queries[head];
                    // The final frame timestamp also gates every preceding scope in this batch.
                    if(!queryready(frame.queries[1])) break;
                    double elapsed[PASS_COUNT] = {};
                    PassSet valid;
                    loopi(frame.used)
                    {
                        const uint64_t start = queryresult(frame.queries[2*i]), finish = queryresult(frame.queries[2*i + 1]);
                        const Pass pass = frame.passes[i];
                        if(finish < start) frame.incomplete.set(pass);
                        else
                        {
                            const double ms = double(finish - start)*1e-6;
                            elapsed[pass] += ms;
                            valid.set(pass);
                            frame.legacyresults[i].publish(float(ms));
                        }
                    }
                    valid &= ~frame.incomplete;
                    PassSet spatial, reconstruction;
                    for(int i = GI_SPATIAL_1; i <= GI_SPATIAL_32; ++i) spatial.set(i);
                    reconstruction = spatial;
                    reconstruction.set(GI_TEMPORAL).set(GI_VARIANCE).set(GI_UPSAMPLE).set(GI_CHECKERBOARD_RECONSTRUCT);
                    PassSet gi = reconstruction;
                    gi.set(GI_TRACE).set(GI_PACKED_TRACE).set(GI_PREVIEW_TRACE).set(GI_ACCUMULATE).set(GI_ADAPTIVE_ACCUMULATE)
                      .set(GI_COMPOSE).set(GI_ENVIRONMENT_DISTRIBUTION).set(GI_EMITTER_DISTRIBUTION);
                    for(int i = GI_PROFILE_FULL; i <= GI_PROFILE_EMITTER_OFF; ++i) gi.set(i);
                    const auto sum = [&](Pass pass, const PassSet &components)
                    {
                        const PassSet measured = valid & components;
                        if(measured.none() || (frame.incomplete & components).any()) return;
                        double ms = 0;
                        loopi(pass) if(measured[i]) ms += elapsed[i];
                        elapsed[pass] = ms;
                        valid.set(pass);
                    };
                    sum(GI_SPATIAL_TOTAL, spatial);
                    sum(GI_RECONSTRUCTION_TOTAL, reconstruction);
                    sum(GI_TOTAL, gi);
                    sum(SKYBAKE_TOTAL, skybakepasses);
                    sum(GIBAKE_TOTAL, gibakepasses);
                    sum(LIGHTMAP_VISIBLE_TOTAL, ondemandpasses);
                    sum(BAKED_ATLAS_TOTAL, bakedatlaspasses);
                    sum(PROBE_TOTAL, probepasses);
                    loopi(PASS_COUNT) if(valid[i]) record(frame.number, Pass(i), elapsed[i]);
                    head = (head + 1)%QUERY_FRAMES;
                    --pending;
                }
            }
        }

        VARP(renderprofiler, 0, 0, 1);
        VARP(renderprofilerhistory, 1, 120, MAX_HISTORY);

        unsigned int recordingframe;
        bool sessionactive;

        bool timestampsupported()
        {
            if(!timestampchecked)
            {
                timestampchecked = true;
                GLint bits = 0;
                if(hasTQ && glQueryCounter_ && glGetQueryiv_ && glGenQueries_ && glDeleteQueries_ &&
                   glGetQueryObjectiv_ && glGetQueryObjectui64v_) glGetQueryiv_(GL_TIMESTAMP, GL_QUERY_COUNTER_BITS, &bits);
                timestamps = bits > 0;
            }
            return timestamps;
        }

        bool queryready(unsigned int query)
        {
            GLint available = GL_FALSE;
            glGetQueryObjectiv_(query, GL_QUERY_RESULT_AVAILABLE, &available);
            return available != GL_FALSE;
        }

        uint64_t queryresult(unsigned int query)
        {
            GLuint64EXT value = 0;
            glGetQueryObjectui64v_(query, GL_QUERY_RESULT, &value);
            return value;
        }

        void beginframe(bool scene)
        {
            sessionactive = true;
            if(!timestampsupported()) return;
            poll();
            if(!scene || pending == QUERY_FRAMES) return;

            if(!++serial) ++serial;
            Sample &sample = history[serial%HISTORY_SLOTS];
            sample.number = serial;
            sample.valid.reset();
            recording = &queries[(head + pending)%QUERY_FRAMES];
            recording->number = recordingframe = serial;
            recording->used = 0;
            recording->incomplete.reset();
            activepasses.reset();
            if(begin(FRAME) < 0)
            {
                recording = NULL;
                recordingframe = 0;
            }
        }

        void endframe()
        {
            if(!recording) return;
            end(0);
            ++pending;
            visiblepasses = activepasses;
            recording = NULL;
            recordingframe = 0;
        }

        unsigned int track(Pass pass)
        {
            if(!recordingframe || drawtex) return 0;
            activepasses.set(pass);
            if(pass >= GI_SPATIAL_1 && pass <= GI_SPATIAL_32) activepasses.set(GI_SPATIAL_TOTAL);
            if(pass == GI_TEMPORAL || pass == GI_VARIANCE || pass == GI_UPSAMPLE || pass == GI_CHECKERBOARD_RECONSTRUCT ||
               (pass >= GI_SPATIAL_1 && pass <= GI_SPATIAL_32))
                activepasses.set(GI_RECONSTRUCTION_TOTAL);
            if(pass >= GI_TRACE && pass <= GI_CHECKERBOARD_RECONSTRUCT && pass != GI_EMITTER_CANDIDATES_CPU)
                activepasses.set(GI_TOTAL);
            if(skybakepasses[pass]) activepasses.set(SKYBAKE_TOTAL);
            if(gibakepasses[pass]) activepasses.set(GIBAKE_TOTAL);
            if(ondemandpasses[pass]) activepasses.set(LIGHTMAP_VISIBLE_TOTAL);
            if(bakedatlaspasses[pass]) activepasses.set(BAKED_ATLAS_TOTAL);
            if(probepasses[pass]) activepasses.set(PROBE_TOTAL);
            return recordingframe;
        }

        void record(unsigned int frame, Pass pass, double ms)
        {
            if(!frame || !renderprofiler) return;
            Sample &sample = history[frame%HISTORY_SLOTS];
            if(sample.number != frame) return;
            if(sample.valid[pass]) sample.ms[pass] += float(ms);
            else
            {
                sample.ms[pass] = float(ms);
                sample.valid.set(pass);
            }
            if(pass == GI_TRACE || pass == GI_PACKED_TRACE || pass == GI_ACCUMULATE || pass == GI_ADAPTIVE_ACCUMULATE)
                lighting::gi::recordprogressiveprofile(frame, ms, pass == GI_ACCUMULATE || pass == GI_ADAPTIVE_ACCUMULATE);
            if(pass == FRAME)
            {
                latestframe = frame;
                framems = float(ms);
            }
            dirty = true;
        }

        int begin(Pass pass)
        {
            if(!recording || (pass != FRAME && !track(pass))) return -1;
            if(recording->used >= MAX_SCOPES)
            {
                recording->incomplete.set(pass);
                return -1;
            }
            if(recording->used == recording->allocated)
            {
                const int count = min(16, MAX_SCOPES - recording->allocated);
                glGenQueries_(2*count, recording->queries + 2*recording->allocated);
                if(!recording->queries[2*recording->allocated])
                {
                    recording->incomplete.set(pass);
                    return -1;
                }
                recording->allocated += count;
            }
            const int scope = recording->used++;
            recording->passes[scope] = pass;
            recording->legacyresults[scope] = {};
            glQueryCounter_(recording->queries[2*scope], GL_TIMESTAMP);
            return scope;
        }

        void end(int scope)
        {
            if(recording) glQueryCounter_(recording->queries[2*scope + 1], GL_TIMESTAMP);
        }

        Timer::Timer(const char *name, Pass pass, bool enabled, bool shared) : legacy(NULL), scope(-1)
        {
            if(!enabled || shared) return;
            if(!recordingframe || drawtex) legacy = begintimer(name);
            else
            {
                scope = begin(pass);
                if(scope >= 0) recording->legacyresults[scope] = legacyresult(name);
            }
        }

        Timer::~Timer()
        {
            end();
        }

        void Timer::end()
        {
            if(scope >= 0)
            {
                profiling::end(scope);
                scope = -1;
            }
            if(legacy)
            {
                endtimer(legacy);
                legacy = NULL;
            }
        }

        void cleanup()
        {
            for(QueryFrame &frame : queries)
            {
                if(frame.allocated) glDeleteQueries_(2*frame.allocated, frame.queries);
                memset(frame.queries, 0, sizeof(frame.queries));
                frame.allocated = 0;
            }
            for(Sample &sample : history) sample = {};
            memset(summaries, 0, sizeof(summaries));
            recording = NULL;
            recordingframe = latestframe = 0;
            reflectionsettingsvalid = false;
            reflectionstart = 0;
            activepasses.reset();
            visiblepasses.reset();
            head = pending = displayedwindow = 0;
            framems = -1;
            sessionactive = dirty = false;
            timestampchecked = timestamps = false;
        }

        void reflectionsettings(unsigned long long settings, int viewwidth, int viewheight, int width, int height)
        {
            if(reflectionsettingsvalid && settings == lastreflectionsettings && viewwidth == reflectionviewwidth &&
               viewheight == reflectionviewheight && width == reflectionwidth && height == reflectionheight) return;
            reflectionsettingsvalid = true;
            lastreflectionsettings = settings;
            reflectionwidth = width;
            reflectionheight = height;
            reflectionviewwidth = viewwidth;
            reflectionviewheight = viewheight;
            reflectionstart = recordingframe ? recordingframe : serial + 1;
            for(int i = RT_REFLECTION_TRACE_SHADE; i < PHYSICAL_VISIBILITY_ANY; ++i) summaries[i] = {};
            dirty = true;
        }

        static void refresh(bool immediate = false)
        {
            if(displayedwindow == renderprofilerhistory && (!dirty || (!immediate && totalmillis - lastrefresh < HUD_INTERVAL))) return;
            displayedwindow = renderprofilerhistory;
            lastrefresh = totalmillis;
            dirty = false;
            loopi(PASS_COUNT)
            {
                float values[MAX_HISTORY];
                double sum = 0;
                int count = 0;
                loopj(displayedwindow)
                {
                    const unsigned int number = latestframe - j;
                    if(i >= RT_REFLECTION_TRACE_SHADE && i < PHYSICAL_VISIBILITY_ANY && number < reflectionstart) continue;
                    const Sample &sample = history[number%HISTORY_SLOTS];
                    if(sample.number != number || !sample.valid[i]) continue;
                    values[count++] = sample.ms[i];
                    sum += sample.ms[i];
                }
                if(count)
                {
                    std::sort(values, values + count);
                    summaries[i] = { float(sum/count), values[(95*count + 99)/100 - 1], values[(99*count + 99)/100 - 1], count };
                }
                else summaries[i] = {};
            }
        }

        ICOMMAND(rtprofiler, "", (),
        {
            if(!renderprofiler)
            {
                conoutf("Enable renderprofiler to collect RT profiling samples");
                return;
            }
            refresh(true);
            if(raytracing::ready()) conoutf("%s", raytracing::profilesummary());
            if(const char *summary = raytracing::reflectionprofile()) conoutf("%s", summary);
            loopi(raytracing::REFLECTION_SURFACES)
                if(const char *resolution = raytracing::reflectionresolutionprofile(raytracing::ReflectionSurface(i), true))
                    conoutf("%s", resolution);
            if(const char *work = raytracing::reflectionworkprofile()) conoutf("%s", work);
            if(const char *material = raytracing::reflectionmaterialprofile()) conoutf("%s", material);
            if(const char *resolution = lighting::lightingresolutionprofile()) conoutf("%s", resolution);

            bool reported = false;
            for(int i = LIGHTING; i < FRAME; ++i)
            {
                if(i > LIGHT_UPLOAD && i < RT_UPLOAD) continue;
                const Summary &row = summaries[i];
                if(!row.count) continue;
                const char *format = "%.2f";
                if(i < RT_STATIC_NODES || (i >= RT_REFLECTION_ALL && i <= RT_REFLECTION_UPSCALE) || i >= PHYSICAL_VISIBILITY_ANY)
                    format = "%.2f ms";
                else if(i == RT_SSR_SUCCESS || i == RT_WATER_SSR_SUCCESS || i == RT_GLASS_SSR_SUCCESS) format = "%.2f%%";
                else if(i == RT_FALLBACK_MASK_VRAM || i == RT_FALLBACK_RAY_VRAM || i == RT_REFLECTION_RECEIVER_VRAM) format = "%.1f KiB";
                else if(i == RT_SSR_RAYS || i == RT_SSR_HITS || i == RT_FALLBACK_RAYS ||
                        i == RT_WATER_FALLBACK_RAYS || i == RT_GLASS_FALLBACK_RAYS) format = "%.0f";
                string average;
                string p95;
                string p99;
                formatstring(average, format, row.average);
                formatstring(p95, format, row.p95);
                formatstring(p99, format, row.p99);
                conoutf("%s  AVG %s  P95 %s  P99 %s", labels[i], average, p95, p99);
                reported = true;
            }
            if(!reported) conoutf("No lighting or RT profiling samples available");
            const Summary &frame = summaries[FRAME];
            if(frame.count) conoutf("Total GPU frame (%d samples)  AVG %.2f ms  P95 %.2f ms  P99 %.2f ms",
                                    frame.count, frame.average, frame.p95, frame.p99);
        });

        void draw(int width, int height, float scale, int top)
        {
            refresh();
            const char *title = "\f2SAUERRACT  |  GLOBAL GPU PROFILER";
            const PassSet &passes = recordingframe ? activepasses : visiblepasses;
            const auto onscreen = [&](int pass)
            {
                if(!passes[pass] || (pass >= SKYBAKE_RECEIVERS && pass <= LIGHTMAP_ATLAS_DRAW)) return false;
                if(passes[RT_SHADOW_TOTAL] &&
                   (pass == PHYSICAL_LIGHTING || (pass >= PHYSICAL_VISIBILITY_ANY && pass <= PHYSICAL_VISIBILITY_CLOSEST) ||
                    (pass >= PHYSICAL_SIGNAL_GENERATION && pass <= PHYSICAL_LIGHTING_DIAGNOSTIC) ||
                    (pass >= PHYSICAL_TEMPORAL_TRACE && pass <= PHYSICAL_CHECKERBOARD_FALLBACK_PROBE))) return false;
                return pass < RT_UPLOAD || (pass >= RT_REFLECTION_ALL && pass <= RT_REFLECTION_UPSCALE) || pass >= PHYSICAL_VISIBILITY_ANY;
            };
            int rows = 0;
            float labelwidth = text_widthf("Render pass");
            loopi(FRAME) if(onscreen(i))
            {
                labelwidth = max(labelwidth, text_widthf(labels[i]));
                ++rows;
            }
            const float step = FONTH*1.05f, columnwidth = 3.2f*FONTH;
            const char *resolution = raytracing::reflectionresolutionprofile();
            const char *lightingresolution = lighting::lightingresolutionprofile();
            float panelwidth = max(text_widthf(title), labelwidth + 3*columnwidth + FONTH);
            if(resolution) panelwidth = max(panelwidth, text_widthf(resolution));
            if(lightingresolution) panelwidth = max(panelwidth, text_widthf(lightingresolution));
            const int headerrows = 4 + int(resolution != nullptr) + int(lightingresolution != nullptr);
            const float units = min(scale*0.85f, min(width/(panelwidth + FONTH), (height - top)/((rows + headerrows)*step)));
            if(units <= 0) return;
            const float x = width/units - panelwidth - FONTH/2.0f;
            float y = top/units + FONTH/2.0f;
            pushhudscale(units);
            resethudshader();
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            draw_text(title, x, y);
            y += step;
            if(resolution)
            {
                draw_text(resolution, x, y);
                y += step;
            }
            if(lightingresolution)
            {
                draw_text(lightingresolution, x, y);
                y += step;
            }
            if(!timestamps) draw_text("GPU timestamps unavailable", x, y);
            else if(framems < 0) draw_text("GPU timings pending", x, y);
            else
            {
                const float firstcolumn = x + labelwidth + FONTH;
                const float columns[] = { firstcolumn, firstcolumn + columnwidth, firstcolumn + 2*columnwidth };
                draw_text("\f2Render pass", x, y);
                draw_text("\f2AVG", columns[0], y);
                draw_text("\f2P95", columns[1], y);
                draw_text("\f2P99", columns[2], y);
                y += step;
                loopi(FRAME) if(onscreen(i))
                {
                    const Summary &row = summaries[i];
                    draw_text(labels[i], x, y);
                    const float values[] = { row.average, row.p95, row.p99 };
                    loopj(3)
                    {
                        if(row.count) draw_textf("%.2f ms", columns[j], y, values[j]);
                        else draw_text("-", columns[j], y);
                    }
                    y += step;
                }
                draw_textf("\f2TOTAL GPU FRAME  \f7%.2f ms", x, y, framems);
            }
            pophudmatrix();
        }
    }
}
