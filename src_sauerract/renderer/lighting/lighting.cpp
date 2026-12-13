#include "../../engine/engine.h"
#include "../hdr.h"
#include "../raytracing/raytracing.h"
#include "lighting.h"
#include "baking/lightmap.h"
#include "baking/worlddebug.h"
#include "gi/gi.h"
#include "probes/probes.h"

extern int tqaaframe, amd_eal_bug;

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            bool mapready, preparationpending, requested, active, viewhmmreceiver, backendsetting;
            DirectLayout layout, shadinglayout, capturelayout;
            VisibilityShader visibilityshader, diagnosticshader;
            Shader *baseshader, *captureshader, *directshader, *signaldisplay, *temporalshader;
            Shader *temporalcompose, *temporalreconstruction, *temporaldiagnostic;
            Shader *varianceshader, *spatialshader, *spatialdisplay;
            Shader *scaledtemporalshader, *reducedcompose;
            bool variancedisplay, temporalhasmoments;
            int temporalvariant = -1;
            int samplecount, temporalsignals, scaledsignals;
            LightingStatistics statistics;
            Uint64 initializationstart;

            bool needsvisibility(bool &mappedlocals)
            {
                if(editmode && fullbright) return false;
                GPULight sun;
                if(mapsun(sun) && (sun.metadata[2] & ENABLED)) return true;
                if(!lightingpoint && !lightingspot && !lightingarea) return false;

                const vector<extentity *> &lights = entities::getents();
                loopv(lights)
                {
                    const extentity &light = *lights[i];
                    if(!(lightingpoint && mappoint(light)) && !(lightingspot && mapspot(light)) && !(lightingarea && maparea(light))) continue;
                    if(light.attr1 <= 0 || !(light.attr2 || light.attr3 || light.attr4 || light.secondary.radius > 0))
                        continue;
                    mappedlocals = true;
                    if(light.shadow.enabled > 0 || (light.shadow.enabled < 0 && !(light.attr5 & L_NOSHADOW))) return true;
                }
                return false;
            }

            void selectphysical(bool enabled)
            {
                if(enabled == active) return;
                active = enabled;
                invalidatelightinghistory();
                tqaaframe = 0;
                reseteyeadaptation();
            }

            void resetphysical(bool releasebakeresources = false)
            {
                selectphysical(false);
                cleanupvisibility();
                if(releasebakeresources)
                {
                    gi::cleanup();
                    cleanupsky();
                }
                else gi::deactivate();
                cleanupsignals();
                cleanuptemporal();
                releaselightstorage(releasebakeresources);
                visibilityshader = {};
                diagnosticshader = {};
                shadinglayout = capturelayout = {};
                baseshader = captureshader = directshader = nullptr;
                temporalcompose = temporalreconstruction = temporaldiagnostic = nullptr;
                temporalvariant = -1;
                signaldisplay = nullptr;
                temporalshader = varianceshader = spatialshader = spatialdisplay = nullptr;
                reducedcompose = nullptr;
                statistics = {};
                variancedisplay = false;
                temporalhasmoments = viewhmmreceiver = false;
                samplecount = temporalsignals = scaledsignals = 0;
                initializationstart = 0;
            }
        }

        VARFP(raytracedlighting, 0, 0, 1,
        {
            if(backendsetting != bool(raytracedlighting))
            {
                backendsetting = raytracedlighting != 0;
                preparationpending = backendsetting;
                requested = false;
                resetphysical();
            }
        });
        VARFP(lightingrasterparity, 0, 1, 1, invalidatelightinghistory(TEMPORAL_DIRECT));
        // Older configs still issue "lighting 0" or "lighting 1".
        ICOMMAND(lighting, "iN", (int *mode, int *numargs),
        {
            if(*numargs > 0) setvar("raytracedlighting", *mode);
            if(!*numargs) conoutf("raytracedlighting = %d", raytracedlighting);
            intret(raytracedlighting);
        });
        VAR(lightingdebug, 0, 0, 3);

        void maploaded()
        {
            mapready = true;
            preparationpending = true;
            baking::queuemaplightingload();
            invalidatelightinghistory();
        }

        void mapunloaded()
        {
            mapready = false;
            preparationpending = false;
            requested = false;
            resetphysical(true);
            baking::clearworldreceiver();
            baking::unloadlightmaps();
            baking::clearlightmapplanes();
            clearmaplights();
        }

        void beginview(int samples, bool preserve, bool hmmreceiver, bool loading)
        {
            if(mapready) probes::beginview();
            if(!raytracedlighting || !mapready)
            {
                if(requested)
                {
                    requested = false;
                    resetphysical();
                }
                return;
            }

            const bool separateprobes = probes::active();
            const DirectLayout current = { !samples ? SINGLE : !preserve ? RESOLVE : hasMSS ? PER_SAMPLE : MASKED_SAMPLES,
                                           gdepthformat, usepacknorm(), NO_CAPTURE, glslversion >= 430 && samplingtexture() != 0,
                                           separateprobes ? 2 : int(baking::lightmapbakesignalmode() != 0), lightingrasterparity != 0 };
            if(!requested || !(layout == current))
            {
                initializationstart = shadercompileprofile ? SDL_GetPerformanceCounter() : 0;
                baseshader = loaddirectshader(current);
                captureshader = nullptr;
                capturelayout = {};
                temporalvariant = -1;
            }
            layout = shadinglayout = current;
            viewhmmreceiver = hmmreceiver;
            requested = true;
            samplecount = samples;
            directshader = baseshader;
            visibilityshader = {};
            diagnosticshader = {};
            temporalshader = signaldisplay = varianceshader = spatialshader = spatialdisplay = nullptr;
            scaledtemporalshader = reducedcompose = nullptr;
            variancedisplay = false;
            temporalsignals = scaledsignals = 0;
            statistics = {};
            gi::requestworlddebug(directshader != nullptr);
            if(!directshader)
            {
                updatevisibility(false);
                selectphysical(false);
                return;
            }
            bool mappedlocals = false;
            const bool shadows = needsvisibility(mappedlocals);
            // Mapped local emitters also use the HMM receiver normal in the visibility permutation.
            const bool hmmvisibility = hmmreceiver && mappedlocals;
            const bool skydebug = !lightingdebug && skydebugvisibilityrequested() && skytracedebug();
            const bool diagnostics = !lightingdebug && visibilitydiagnosticsrequested();
            updatevisibility(shadows || hmmvisibility || skydebug || diagnostics);
            if(loading && (shadows || hmmvisibility || skydebug || diagnostics)) raytracing::waitforscene();
            if(shadows || hmmvisibility) visibilityshader = preparevisibilityshader(layout, hmmreceiver, false);
            // Choose the backend before G-buffer and atlas work. Legacy keeps its shadows while RT is queued.
            if((shadows && !visibilityshader.shader) || visibilityshader.pending)
            {
                selectphysical(false);
                return;
            }

            if(skydebug || diagnostics) diagnosticshader = preparevisibilityshader(layout, hmmreceiver, !skydebug, skydebug);
            selectphysical(true);
        }

        static void setupcapture(int direct)
        {
            const int available = editmode && fullbright ? 0 : TEMPORAL_DIRECT;
            const int scaledrequests = available & ((direct ? TEMPORAL_DIRECT : 0) | scaleddiagnosticrequests());
            const int samples = samplecount;
            const int scaled = setupscaledlighting(samples, !lightingdebug && maxdrawbufs >= 3 ? scaledrequests : 0);
            // Delta is evaluated natively unless checkerboard stores it in the reduced signal or a full grid supplies incident records.
            const int radiance = ((direct & DIRECT_DIFFUSE) ? TEMPORAL_DIRECT : 0) | scaled;
            const int selected = 1 << lightingtemporalsignal;
            const bool momentssupported = maxdrawbufs >= 5 && hwtexunits >= 13 && !amd_eal_bug;
            const int debugsignal = 1 << lightingspatialsignal;
            Shader *spatialdiagnostic = !lightingdebug && lightingspatialdebug && (available & debugsignal) ? loadspatialdebugshader() : nullptr;
            Shader *variancediagnostic = !lightingdebug && !spatialdiagnostic && lightingvariancedebug ? loadvariancedebugshader() : nullptr;
            const int historydebug = (lightingtemporaldebug || variancediagnostic) ? selected & available : 0;
            const int spatialdemand = spatialrequests() & (radiance | (spatialdiagnostic ? debugsignal : 0));
            const int variancedebugsignal = variancediagnostic ? lightingvariance & selected & available : 0;
            const int debugmoments = lightingvariancedebug <= 2 ? variancedebugsignal : 0;
            const int debugvariance = spatialdiagnostic && lightingspatialdebug == 3 ? debugsignal :
                                      lightingvariancedebug == 3 ? variancedebugsignal : 0;
            Shader *variance = !lightingdebug && momentssupported && (spatialdemand | debugvariance) ? loadvarianceshader(layout) : nullptr;
            Shader *spatialfilter = variance && spatialdemand ? loadspatialshader(layout) : nullptr;
            const int spatialsignals = spatialfilter ? spatialdemand : 0;
            const int reconstructionrequests = lightingdebug ? 0 : (temporalrequests() & radiance) | spatialsignals |
                                               (spatialdiagnostic ? debugsignal : historydebug);
            const int signals = reconstructionrequests | scaled;
            if(maxdrawbufs >= 3 && (lightingdebug || signals))
            {
                // The explicit location workaround only binds outputs 0 through 3.
                const int varianceoutputs = variance ? (spatialsignals | debugvariance) & reconstructionrequests : 0;
                const int momentoutputs = momentssupported ? (debugmoments | varianceoutputs) & reconstructionrequests : 0;
                const bool moments = momentoutputs != 0;
                const int variant = lightingtemporalvalidation + 2*int(lightingtemporaldebug != 0) + 4*int(moments);
                if(signals && temporalvariant != variant)
                {
                    temporalcompose = loadsignalcompositor(layout, 0);
                    temporalreconstruction = moments ? loadtemporalshader(layout, lightingtemporaldebug != 0, true) : nullptr;
                    temporalhasmoments = temporalreconstruction != nullptr;
                    if(!temporalreconstruction)
                    {
                        temporalreconstruction = loadtemporalshader(layout, lightingtemporaldebug != 0, false);
                    }
                    temporaldiagnostic = lightingtemporaldebug ? loadtemporaldebugshader() : nullptr;
                    temporalvariant = variant;
                }
                Shader *compositor = lightingdebug ? loadsignalcompositor(layout, lightingdebug) : spatialdiagnostic ? spatialdiagnostic :
                                     variancediagnostic ? variancediagnostic :
                                     lightingtemporaldebug ? temporaldiagnostic : temporalcompose;
                Shader *reconstruction = signals ? temporalreconstruction : nullptr;
                if(compositor && (lightingdebug || reconstruction))
                {
                    Shader *reduced = reconstruction;
                    if((scaled & reconstructionrequests) && samples && layout.mode != RESOLVE)
                    {
                        DirectLayout reducedlayout = layout;
                        reducedlayout.mode = RESOLVE;
                        reduced = loadtemporalshader(reducedlayout, lightingtemporaldebug != 0, temporalhasmoments);
                    }
                    const int activescaled = reduced ? scaled : scaled & ~reconstructionrequests;
                    const SignalCapture capture = lightingdebug ? DEBUG_CAPTURE : TEMPORAL_CAPTURE;
                    if(capturelayout.capture != capture)
                    {
                        capturelayout = layout;
                        capturelayout.capture = capture;
                        if(layout.mode == RESOLVE && capture == DEBUG_CAPTURE)
                            capturelayout.mode = hasMSS ? RESOLVE_PER_SAMPLE_SIGNALS : RESOLVE_MASKED_SIGNALS;
                        captureshader = loaddirectshader(capturelayout);
                    }
                    if(captureshader)
                    {
                        VisibilityShader visibility;
                        if(visibilityshader.shader) visibility = preparevisibilityshader(capturelayout, viewhmmreceiver, false);
                        if(!visibility.pending && (visibility.shader || !visibilityshader.shader))
                        {
                            if(compositor == temporalcompose && activescaled && !(reconstructionrequests & ~activescaled))
                                reducedcompose = loadreducedcompositor(layout, viewhmmreceiver, visibility);
                            if(setupsignals(capturelayout.capturesamples(samples), capture == DEBUG_CAPTURE,
                                            compactlightingmask(activescaled, reconstructionrequests), reducedcompose != nullptr))
                            {
                                shadinglayout = capturelayout;
                                directshader = captureshader;
                                visibilityshader = visibility;
                                signaldisplay = compositor;
                                temporalshader = reconstruction;
                                temporalsignals = reconstructionrequests;
                                scaledsignals = activescaled;
                                scaledtemporalshader = reduced;
                                varianceshader = temporalhasmoments && varianceoutputs ? variance : nullptr;
                                if(temporalhasmoments) statistics = { momentoutputs, varianceoutputs };
                                spatialshader = varianceshader ? spatialfilter : nullptr;
                                spatialdisplay = spatialdiagnostic;
                                variancedisplay = !spatialdisplay && variancediagnostic != nullptr;
                            }
                        }
                    }
                }
            }
            else cleanupsignals();
            if(!temporalshader) cleanuptemporal();

            if(initializationstart)
            {
                double elapsed = 1000.0*(SDL_GetPerformanceCounter() - initializationstart)/SDL_GetPerformanceFrequency();
                logoutf("Physical lighting initialization %.3f ms", elapsed);
                initializationstart = 0;
            }
        }

        bool physical()
        {
            return active && !drawtex;
        }

        bool preparationneeded()
        {
            return mapready && preparationpending && raytracedlighting;
        }

        void prepareview(int samples, bool preserve, bool hmmreceiver)
        {
            preparationpending = false;
            beginview(samples, preserve, hmmreceiver, true);
            if(!physical())
            {
                if(baseshader) conoutf(CON_WARN, "Required ray-traced visibility is unavailable. Using Legacy lighting.");
                return;
            }

            preloadlocaldepthshader(samples != 0);
            if(layout.indirect) baking::preloadbakedsignalshader(samples != 0);
            // Camera visibility can add or remove direct signal demand on any frame.
            setupcapture(0);
            setupcapture(DIRECT_DIFFUSE);
            if(spatialshader) preloadfiltershaders(samples);
            preloadsignaldebugshaders(samples, scaledsignals);
            if(!lightingdebug)
            {
                if(!probes::active() && lightingskydebug && (!diagnosticshader.shader || !diagnosticshader.skydebug))
                    loadskydebugshader(layout);
                const int localmode = abs(diagnosticshader.localdebug)%20;
                if(lightingsamplingdebug && !diagnosticshader.mode && !diagnosticshader.skydebug && localmode != 1 && localmode != 2)
                    loadsamplingdebugshader(layout);
            }
        }

        void updatelights()
        {
            if(!mapready || drawtex) return;
            const bool direct = physical();
            const bool probebake = probes::bakingactive();
            const bool bake = baking::lightmapbakerunning(baking::SKY_BAKE) || baking::lightmapbakerunning(baking::INDIRECT_BAKE) ||
                              baking::lightmapbakeautomatic(baking::SKY_BAKE) || baking::lightmapbakeautomatic(baking::INDIRECT_BAKE) ||
                              probebake;
            bool lightsready = false;
            if(direct || (bake && bakelightstoragesupported()))
            {
                const int demand = collectlightstorage(direct);
                int width = 0, height = 0;
                bool checkerboard = false;
                if(direct)
                {
                    setupcapture(demand);
                    checkerboard = (scaledsignals & TEMPORAL_DIRECT) != 0 && directcapturesize(width, height);
                    const int recorddemand = DIRECT_SPECULAR | (checkerboard ? 0 : DIRECT_DELTA);
                    if(!(demand & recorddemand)) width = height = 0;
                }
                lightsready = synclightstorage(width, height, checkerboard, direct);
                if(direct && !lightsready)
                {
                    resetphysical();
                    if(bake && bakelightstoragesupported())
                    {
                        collectlightstorage(false);
                        lightsready = synclightstorage(0, 0, false, false);
                    }
                }
            }
            baking::renderlightmapbakes(lightsready);
            probes::update(lightsready, probebake);
        }

        void shadeopaque(const OpaqueInputs &inputs)
        {
            if(!lightingdebug)
            {
                if(!probes::active() && lightingskydebug && (!diagnosticshader.shader || !diagnosticshader.skydebug))
                {
                    if(Shader *debug = loadskydebugshader(layout))
                    {
                        shadedirect(inputs, *debug, layout, samplecount, {}, nullptr, true, true);
                        return;
                    }
                }
                const int localmode = abs(diagnosticshader.localdebug)%20;
                if(lightingsamplingdebug && !diagnosticshader.mode && !diagnosticshader.skydebug && localmode != 1 && localmode != 2)
                {
                    if(Shader *debug = loadsamplingdebugshader(layout))
                    {
                        shadedirect(inputs, *debug, layout, samplecount, {}, nullptr, false, true);
                        return;
                    }
                }
                if(diagnosticshader.shader &&
                   shadedirect(inputs, *diagnosticshader.shader, layout, samplecount, diagnosticshader, nullptr, diagnosticshader.skydebug, true))
                    return;
            }
            shadedirect(inputs, *directshader, shadinglayout, samplecount, visibilityshader, signaldisplay, false, false,
                        temporalshader, temporalsignals, varianceshader, variancedisplay, spatialshader, spatialdisplay, scaledsignals,
                        scaledtemporalshader, reducedcompose, statistics);
        }

        void cleanup()
        {
            // Standard shader programs are destroyed by the renderer's shader manager.
            preparationpending = mapready;
            requested = false;
            resetphysical(true);
        }
    }
}
