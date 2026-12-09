#include "../../../engine/engine.h"
#include "../../profiler.h"
#include "../../raytracing/internal.h"
#include "../../renderer.h"
#include "../lighting.h"
#include "gi.h"

#include <inttypes.h>

namespace renderer
{
    namespace lighting
    {
        namespace gi
        {
            namespace
            {
                constexpr int GBUFFER_UNIT = 16, SKY_UNIT = 19, NOISE_UNIT = 20, BASE_UNIT = 22;
                constexpr int STATS_BINDING = 13, STATS_WORDS = 14;
                constexpr const char *shaderfile = "sauerract/config/glsl/lighting/gi/render.cfg";

                struct Target
                {
                    GLuint texture = 0, receiver = 0, fbo = 0;
                    int width = 0, height = 0;

                    void cleanup()
                    {
                        if(fbo) glDeleteFramebuffers_(1, &fbo);
                        if(texture) glDeleteTextures(1, &texture);
                        if(receiver) glDeleteTextures(1, &receiver);
                        *this = {};
                    }

                    static void attach(GLuint &name, GLenum attachment, int w, int h)
                    {
                        glGenTextures(1, &name);
                        if(!name) return;
                        glBindTexture(GL_TEXTURE_RECTANGLE, name);
                        glTexImage2D(GL_TEXTURE_RECTANGLE, 0, GL_RGBA32F, w, h, 0, GL_RGBA, GL_FLOAT, nullptr);
                        glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                        glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                        glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, attachment, GL_TEXTURE_RECTANGLE, name, 0);
                    }

                    bool setup(int w, int h, bool geometry = false)
                    {
                        if(width == w && height == h && (receiver != 0) == geometry) return fbo != 0;
                        cleanup();
                        glGenFramebuffers_(1, &fbo);
                        if(!fbo) return false;

                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
                        attach(texture, GL_COLOR_ATTACHMENT0, w, h);
                        if(geometry)
                        {
                            attach(receiver, GL_COLOR_ATTACHMENT1, w, h);
                            const GLenum attachments[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
                            glDrawBuffers_(2, attachments);
                        }
                        if(!texture || (geometry && !receiver) ||
                           glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                        {
                            cleanup();
                            return false;
                        }
                        width = w;
                        height = h;
                        return true;
                    }

                    void bind() const
                    {
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
                        glViewport(0, 0, width, height);
                    }

                    uint64_t bytes() const
                    {
                        return uint64_t(width)*height*(receiver ? 32 : 16);
                    }
                };

                struct Textures
                {
                    GLenum target;
                    int first, count;
                    GLint names[raytracing::MATERIAL_TEXTURE_UNITS], samplers[raytracing::MATERIAL_TEXTURE_UNITS];

                    Textures(GLenum target, int first, int count) : target(target), first(first), count(count)
                    {
                        const GLenum binding = target == GL_TEXTURE_RECTANGLE ? GL_TEXTURE_BINDING_RECTANGLE :
                                               target == GL_TEXTURE_2D_MULTISAMPLE ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_2D;
                        loopi(count)
                        {
                            glActiveTexture_(GL_TEXTURE0 + first + i);
                            glGetIntegerv(binding, &names[i]);
                            glGetIntegeri_v_(GL_SAMPLER_BINDING, first + i, &samplers[i]);
                            glBindSampler_(first + i, 0);
                        }
                        glActiveTexture_(GL_TEXTURE0);
                    }

                    ~Textures()
                    {
                        loopi(count)
                        {
                            glActiveTexture_(GL_TEXTURE0 + first + i);
                            glBindTexture(target, names[i]);
                            glBindSampler_(first + i, samplers[i]);
                        }
                        glActiveTexture_(GL_TEXTURE0);
                    }

                    void bind(int index, GLuint texture) const
                    {
                        glActiveTexture_(GL_TEXTURE0 + first + index);
                        glBindTexture(target, texture);
                        glActiveTexture_(GL_TEXTURE0);
                    }
                };

                struct DrawState
                {
                    GLint fbo, viewport[4], active;
                    static constexpr GLenum tests[] = { GL_DEPTH_TEST, GL_STENCIL_TEST, GL_BLEND, GL_SCISSOR_TEST };
                    GLboolean enabled[sizeof(tests)/sizeof(*tests)];

                    DrawState()
                    {
                        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
                        glGetIntegerv(GL_VIEWPORT, viewport);
                        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
                        glActiveTexture_(GL_TEXTURE0);
                        loopi(sizeof(tests)/sizeof(*tests))
                        {
                            enabled[i] = glIsEnabled(tests[i]);
                            if(enabled[i]) glDisable(tests[i]);
                        }
                    }

                    ~DrawState()
                    {
                        loopi(sizeof(tests)/sizeof(*tests)) if(enabled[i]) glEnable(tests[i]);
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
                        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
                        glActiveTexture_(active);
                    }
                };

                struct SceneBindings
                {
                    struct Range
                    {
                        GLint buffer = 0;
                        GLint64 start = 0, size = 0;
                    };
                    static constexpr GLuint indices[] = { raytracing::NODE_BINDING, raytracing::TRIANGLE_BINDING,
                                                          raytracing::MATERIAL_BINDING, raytracing::REFLECTION_HANDLE_BINDING, STATS_BINDING };
                    Range previous[sizeof(indices)/sizeof(*indices)];
                    GLint generic;
                    const bool bindless, stats;

                    SceneBindings(bool bindless, bool stats) : bindless(bindless), stats(stats)
                    {
                        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                        loopi(sizeof(indices)/sizeof(*indices)) if(use(i))
                        {
                            const GLuint index = indices[i];
                            Range &range = previous[i];
                            glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, index, &range.buffer);
                            if(!range.buffer) continue;
                            glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, index, &range.start);
                            glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, index, &range.size);
                        }
                    }

                    ~SceneBindings()
                    {
                        loopi(sizeof(indices)/sizeof(*indices)) if(use(i))
                        {
                            const Range &range = previous[i];
                            if(range.size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, indices[i], range.buffer, range.start, range.size);
                            else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, indices[i], range.buffer);
                        }
                        glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
                    }

                    bool use(int index) const
                    {
                        return index < 3 || (index == 3 ? bindless : stats);
                    }
                };

                struct HistoryKey
                {
                    matrix4 view, projection;
                    uint scene, staticgeometry, materials, materialcontent, statics, dynamics, atmosphere;
                    int animatedtime, width, height, nativewidth, nativeheight, samples, depth, bounces, samplesperupdate;
                    bool packednormal, basereceiver, noise;
                    float skyrotation, roughness, specular;
                    vec2 sampleposition;

                    bool changingtransport(const HistoryKey &other) const
                    {
                        return scene != other.scene || dynamics != other.dynamics ||
                               animatedtime != other.animatedtime || skyrotation != other.skyrotation;
                    }

                    const char *invalidation(const HistoryKey &other, bool reproject) const
                    {
                        if(memcmp(projection.a.v, other.projection.a.v, sizeof(matrix4))) return "projection";
                        if(!reproject && memcmp(view.a.v, other.view.a.v, sizeof(matrix4))) return "camera";
                        if(staticgeometry != other.staticgeometry) return "static geometry";
                        if(reproject ? materialcontent != other.materialcontent : materials != other.materials) return "materials";
                        if(statics != other.statics || atmosphere != other.atmosphere) return "static lighting or environment";
                        if(!reproject && changingtransport(other)) return "changing geometry, lights or animated materials";
                        if(width != other.width || height != other.height || nativewidth != other.nativewidth || nativeheight != other.nativeheight ||
                           samples != other.samples || depth != other.depth || bounces != other.bounces ||
                           samplesperupdate != other.samplesperupdate ||
                           packednormal != other.packednormal || basereceiver != other.basereceiver || noise != other.noise ||
                           roughness != other.roughness || specular != other.specular || !(sampleposition == other.sampleposition))
                            return "render or integrator settings";
                        return nullptr;
                    }
                };

                Target raw, history[2], diagnostic, upsampled, composed;
                HistoryKey previous;
                matrix4 previousprojection;
                bool historyvalid, statssubmitted, shaderaliases, diagnosticshaders;
                int historyindex;
                uint frame, nominalcount;
                GLuint statsbuffer;
                const char *status = "disabled", *lastreset = "startup";
                string failedtrace;

                void reset(const char *reason = "manual reset or mode change")
                {
                    lastreset = reason;
                    historyvalid = false;
                    nominalcount = 0;
                    statssubmitted = false;
                }

                Shader *loadtrace(bool bindless, bool msaa, bool packed, bool base, bool stats, bool noise, uint stack, bool &pending)
                {
                    defformatstring(name, "ptgi_trace_%d_%d_%d_%d_%d_%d_%d_%u", bindless, msaa, packed, base, stats, noise,
                                    gdepthformat, stack);
                    if(!strcmp(failedtrace, name)) return nullptr;
                    Shader *program = queueshader(name, pending, "ptgitraceshader %s %d %d %d %d %d %u %d", name, bindless, msaa,
                                                   packed, base, stats, stack, noise);
                    if(!pending && (!program || program == nullshader)) copystring(failedtrace, name);
                    return program;
                }

                bool capabledrawing(bool &bindless, bool &statistics)
                {
                    if(glslversion < 430 || !raytracing::supported() || !glBindSampler_ || !glDrawBuffers_) return false;
                    GLint units = 0, blocks = 0, bindings = 0;
                    glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
                    glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
                    glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                    bindless = blocks >= 7 && bindings > raytracing::REFLECTION_HANDLE_BINDING &&
                               SDL_GL_ExtensionSupported("GL_ARB_bindless_texture") && SDL_GL_ExtensionSupported("GL_NV_gpu_shader5");
                    statistics = bindings > STATS_BINDING && blocks >= (bindless ? 8 : 7);
                    return units > SIGNAL_UNIT && hwtexunits >= (bindless ? 7 : 23) && blocks >= 6 &&
                           bindings > raytracing::MATERIAL_BINDING;
                }

                void setstatus(const char *next)
                {
                    if(!strcmp(status, next)) return;
                    status = next;
                    conoutf("PTGI %s", status);
                }

                Result unavailable(const char *reason)
                {
                    setstatus(reason);
                    reset(reason);
                    return {};
                }

                void bindreceiver(const HistoryKey &key)
                {
                    LOCALPARAMF(giSamplePosition, key.sampleposition.x, key.sampleposition.y);
                    LOCALPARAMF(physicalMaterialScale, key.roughness, key.specular);
                }

                void draw(profiling::Pass pass)
                {
                    const profiling::Scope timer(pass);
                    screenquad();
                }
            }

            VARFP(ptgi, 0, 0, 1, { if(!ptgi) cleanup(); else request(lighting != 0); });
            VARFP(ptgibounces, 1, 4, 16, reset());
            VARFP(ptgisamples, 1, 1, 64, reset());
            FVARFP(ptgiresolution, 0.25f, 0.25f, 1.0f, reset());
            VARFP(ptgiaccumulate, 0, 1, 1, reset());
            VARFP(ptgitemporal, 0, 0, 1, reset());
            VARFP(ptgitemporalframes, 1, 128, 128, reset());
            FVARP(ptgiintensity, 0.0f, 1.0f, 16.0f);
            VARP(ptgidebug, 0, 0, 11);
            VARF(ptgistats, 0, 0, 1,
            {
                if(ptgistats) conoutf("PTGI counters enabled for the next trace. Use ptgireport to read them.");
            });

            ICOMMAND(gireset, "", (),
            {
                failedtrace[0] = 0;
                reset();
            });

            bool enabled()
            {
                return ptgi != 0;
            }

            void request(bool physical)
            {
                raytracing::require(raytracing::DIFFUSE_GI, physical && ptgi);
            }

            void cleanup()
            {
                request(false);
                raw.cleanup();
                loopi(2) history[i].cleanup();
                diagnostic.cleanup();
                upsampled.cleanup();
                composed.cleanup();
                if(statsbuffer) glDeleteBuffers_(1, &statsbuffer);
                statsbuffer = 0;
                status = "disabled";
                failedtrace[0] = 0;
                shaderaliases = diagnosticshaders = false;
                reset();
            }

            void bindparams(const Result &result)
            {
                LOCALPARAMI(physicalGIState, result.texture != 0, result.debug);
            }

            Result render(const OpaqueInputs &inputs, int samples)
            {
                if(!ptgi) return {};
                if(editmode && fullbright) return unavailable("fullbright");
                if(!raytracing::prepare() || raytracing::scenepending()) return unavailable("waiting for the traced scene");

                bool bindless, statsSupported;
                if(!capabledrawing(bindless, statsSupported)) return unavailable("OpenGL GI limits unavailable");
                if(!raytracing::preparereflectionmaterials()) return unavailable("waiting for traced materials");
                bindless = bindless && raytracing::preparebindlessmaterials();
                // A single conventional batch still sees the entire traced scene.
                if(!bindless && (hwtexunits < 23 || raytracing::preparereflectionbatches() != 1))
                    return unavailable("this material set requires bindless texture access");

                const bool pathdebug = ptgidebug >= 4 && ptgidebug <= 10, countdebug = ptgidebug == 11;
                statsSupported = statsSupported && glMemoryBarrier_ && glGetBufferSubData_;
                const bool stats = ptgistats && statsSupported;
                const bool msaa = samples > 0;
                const GLuint noise = samplingtexture();
                HistoryKey key = {};
                key.view = cammatrix;
                key.projection = nojittermatrix;
                key.scene = raytracing::generation();
                key.staticgeometry = raytracing::staticgeneration();
                key.materials = raytracing::materialgeneration();
                key.materialcontent = raytracing::tracedmaterialcontentgeneration();
                lightstoragerevisions(key.statics, key.dynamics);
                key.atmosphere = skyatmosphererevision();
                key.animatedtime = raytracing::animatedtracedmaterials() ? lastmillis : 0;
                key.width = max(1, int(ceilf(vieww*ptgiresolution)));
                key.height = max(1, int(ceilf(viewh*ptgiresolution)));
                key.nativewidth = vieww;
                key.nativeheight = viewh;
                key.samples = samples;
                key.depth = gdepthformat;
                key.bounces = ptgibounces;
                key.samplesperupdate = ptgisamples;
                key.packednormal = usepacknorm();
                key.basereceiver = inputs.shadowoffset != 0;
                key.noise = noise != 0;
                key.skyrotation = skyactive() ? getskyboxrotation() : 0;
                key.roughness = pbrroughnessscale;
                key.specular = pbrspecularscale;
                key.sampleposition = msaa && msaapositions.length() ? msaapositions[0] : vec2(0.5f, 0.5f);

                const bool temporal = ptgitemporal != 0;
                const bool usehistory = temporal || ptgiaccumulate;
                if(historyvalid)
                    if(const char *reason = key.invalidation(previous, temporal)) reset(reason);
                const bool changing = temporal && historyvalid && key.changingtransport(previous);
                previous = key;
                const bool reduced = key.width != vieww || key.height != viewh;
                const GLenum gtarget = msaa ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;

                if(!shaderaliases) shaderaliases = execfile(shaderfile);
                if(!shaderaliases) return unavailable("GI shaders unavailable");
                if(countdebug && !diagnosticshaders)
                {
                    diagnosticshaders = execfile("sauerract/config/glsl/lighting/gi/debug.cfg");
                    if(!diagnosticshaders) return unavailable("GI diagnostic shaders unavailable");
                }
                bool pending = false;
                Shader *trace = loadtrace(bindless, msaa, key.packednormal, key.basereceiver, statsSupported, key.noise,
                                          max(64u, raytracing::traversalstackwords()), pending);
                if(!trace || trace == nullshader) return unavailable(pending ? "waiting for GI trace shader" : "GI trace shader failed");
                Shader *accumulate = nullptr, *upsample = nullptr, *compose = nullptr, *count = nullptr;
                if(temporal)
                {
                    defformatstring(name, "ptgi_temporal_%d_%d_%d_%d", msaa, gdepthformat, key.packednormal, stats);
                    accumulate = generateshader(name, "ptgitemporalshader %s %d %d %d", name, msaa, key.packednormal, stats);
                }
                else if(ptgiaccumulate)
                    accumulate = generateshader(stats ? "ptgi_accumulate_stats" : "ptgi_accumulate", "ptgiaccumulateshader %s %d",
                                                stats ? "ptgi_accumulate_stats" : "ptgi_accumulate", stats);
                if(reduced)
                {
                    defformatstring(name, "ptgi_upsample_%d_%d", msaa, gdepthformat);
                    upsample = generateshader(name, "ptgiupsampleshader %s %d", name, msaa);
                }
                if(ptgidebug <= 1)
                {
                    defformatstring(name, "ptgi_compose_%d_%d_%d", msaa, gdepthformat, key.packednormal);
                    compose = generateshader(name, "ptgicomposeshader %s %d %d", name, msaa, key.packednormal);
                }
                if(countdebug) count = generateshader("ptgi_count", "ptgicountshader ptgi_count");
                if(usehistory && (!accumulate || accumulate == nullshader))
                    return unavailable(temporal ? "GI temporal shader failed" : "GI accumulation shader failed");
                if(reduced && (!upsample || upsample == nullshader)) return unavailable("GI upsampling shader failed");
                if(ptgidebug <= 1 && (!compose || compose == nullshader)) return unavailable("GI composition shader failed");
                if(countdebug && (!count || count == nullshader)) return unavailable("GI count display shader failed");
                const DrawState drawstate;
                const Textures sources(GL_TEXTURE_RECTANGLE, 0, temporal ? 3 : 2);
                const Textures gbuffer(gtarget, GBUFFER_UNIT, 3);
                const Textures base(gtarget, BASE_UNIT, key.basereceiver ? 1 : 0);
                const SceneBindings scene(bindless, statsSupported);
                if(!raw.setup(key.width, key.height) ||
                   (usehistory && (!history[0].setup(key.width, key.height, temporal) || !history[1].setup(key.width, key.height, temporal))) ||
                   ((pathdebug || countdebug) && !diagnostic.setup(key.width, key.height)) ||
                   (reduced && !upsampled.setup(vieww, viewh)) || (compose && !composed.setup(vieww, viewh)))
                    return unavailable("GI framebuffer allocation failed");
                if(!usehistory) loopi(2) history[i].cleanup();
                if(!reduced) upsampled.cleanup();
                if(!compose) composed.cleanup();

                raw.bind();
                glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_RECTANGLE, pathdebug ? diagnostic.texture : 0, 0);
                const GLenum attachments[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
                glDrawBuffers_(pathdebug ? 2 : 1, attachments);
                if(!pathdebug && !countdebug) diagnostic.cleanup();
                if(statsSupported)
                {
                    const bool allocate = !statsbuffer;
                    if(allocate) glGenBuffers_(1, &statsbuffer);
                    if(!statsbuffer) return unavailable("GI statistics allocation failed");
                    glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, STATS_BINDING, statsbuffer);
                    if(allocate || stats)
                    {
                        const uint zero[STATS_WORDS] = {};
                        glBufferData_(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero, GL_STREAM_READ);
                    }
                }
                gbuffer.bind(0, inputs.color);
                gbuffer.bind(1, inputs.normal);
                gbuffer.bind(2, inputs.depth);
                if(key.basereceiver) base.bind(0, inputs.shadowoffset);

                const LightStorage storage = lightstorage();
                {
                    const Textures materials(GL_TEXTURE_2D, 0, bindless ? 0 : raytracing::MATERIAL_TEXTURE_UNITS);
                    const SamplingBindings sampling(noise, NOISE_UNIT);
                    const SkyBindings sky(skyactive(), SKY_UNIT, false);
                    trace->set();
                    const GLuint program = trace->program;
                    raytracing::bindscene(glGetUniformLocation_(program, "rtSceneBase"));
                    if(bindless) raytracing::bindbindlessmaterials();
                    else
                    {
                        raytracing::bindreflectionmaterials();
                        raytracing::bindreflectionbatch(glGetUniformLocation_(program, "rtMaterialRange"), 0);
                    }
                    raytracing::bindmaterialstate(glGetUniformLocation_(program, "rtTime"), glGetUniformLocation_(program, "rtLegacyScale"),
                                                  glGetUniformLocation_(program, "rtIgnoreIntersectionFlags"));
                    bindreceiver(key);
                    LOCALPARAMI(giSize, key.width, key.height);
                    LOCALPARAMI(giSettings, ptgisamples, ptgibounces);
                    LOCALPARAMI(giSunSlot, storage.sunactive ? storage.sunslot : -1);
                    LOCALPARAMI(physicalLightCounts, storage.staticcount, storage.dynamiccount);
                    const int sequence = int(frame++ & uint(INT_MAX));
                    LOCALPARAMI(physicalSequence, sequence, 0, sequence);
                    LOCALPARAMI(giDebug, ptgidebug);
                    LOCALPARAMI(giStatsMode, stats, usehistory);
                    sky.bind();
                    draw(profiling::GI_TRACE);
                }

                GLuint signal = raw.texture;
                if(accumulate)
                {
                    if(stats) glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                    const int next = historyindex ^ 1;
                    history[next].bind();
                    sources.bind(0, raw.texture);
                    sources.bind(1, historyvalid ? history[historyindex].texture : 0);
                    accumulate->set();
                    if(temporal)
                    {
                        sources.bind(2, historyvalid ? history[historyindex].receiver : 0);
                        bindreceiver(key);
                        if(historyvalid) LOCALPARAM(giPreviousProjection, previousprojection);
                        const bool sameview = historyvalid && !memcmp(previousprojection.a.v, camprojmatrix.a.v, sizeof(matrix4));
                        LOCALPARAMI(giTemporalSettings, historyvalid, ptgitemporalframes*ptgisamples, sameview, changing);
                    }
                    else LOCALPARAMI(giHistoryValid, historyvalid);
                    draw(temporal ? profiling::GI_TEMPORAL : profiling::GI_ACCUMULATE);
                    if(temporal) previousprojection = camprojmatrix;
                    historyindex = next;
                    historyvalid = true;
                    if(temporal) nominalcount = min(nominalcount + uint(ptgisamples), uint(ptgitemporalframes*ptgisamples));
                    else if(nominalcount <= 16777216u - uint(ptgisamples)) nominalcount += ptgisamples;
                    signal = history[next].texture;
                }
                else nominalcount = ptgisamples;

                if(ptgidebug == 2) signal = raw.texture;
                else if(pathdebug) signal = diagnostic.texture;
                else if(count)
                {
                    diagnostic.bind();
                    sources.bind(0, signal);
                    count->set();
                    screenquad();
                    signal = diagnostic.texture;
                }
                if(upsample)
                {
                    upsampled.bind();
                    sources.bind(0, signal);
                    upsample->set();
                    draw(profiling::GI_UPSAMPLE);
                    signal = upsampled.texture;
                }
                if(compose)
                {
                    composed.bind();
                    sources.bind(0, signal);
                    compose->set();
                    bindreceiver(key);
                    LOCALPARAMF(giIntensity, ptgiintensity);
                    draw(profiling::GI_COMPOSE);
                    signal = composed.texture;
                }

                setstatus(temporal ? (bindless ? "active (bindless, temporal)" : "active (single material batch, temporal)") :
                                     (bindless ? "active (bindless)" : "active (single material batch)"));
                statssubmitted = stats;
                return { signal, ptgidebug };
            }

            ICOMMAND(ptgireport, "", (),
            {
                const uint64_t bytes = raw.bytes() + history[0].bytes() + history[1].bytes() + diagnostic.bytes() + upsampled.bytes() +
                                       composed.bytes() + (statsbuffer ? STATS_WORDS*sizeof(uint) : 0);
                const char *reportstatus = !ptgi ? "disabled" : !lighting ? "requires lighting 1" :
                                           !physical() ? "waiting for Physical lighting in the main view" : status;
                conoutf("PTGI %s, trace %d x %d, depth limit %d, nominal spp %u, %" PRIu64 " bytes",
                        reportstatus, raw.width, raw.height, ptgibounces, nominalcount, bytes);
                if(ptgitemporal) conoutf("PTGI temporal history limit %d frames, last reset: %s", ptgitemporalframes, lastreset);
                if(!statssubmitted)
                {
                    if(ptgistats) conoutf("PTGI counters are waiting for an instrumented trace or are unavailable on this GPU.");
                    return;
                }
                // Explicit console readback only. Normal rendering never waits for these counters.
                GLint previousbuffer;
                glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previousbuffer);
                glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                glBindBuffer_(GL_COPY_READ_BUFFER, statsbuffer);
                uint counters[STATS_WORDS];
                glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, sizeof(counters), counters);
                glBindBuffer_(GL_COPY_READ_BUFFER, previousbuffer);
                uint64_t work[5];
                loopi(5) work[i] = (uint64_t(counters[i + 5]) << 32) | counters[i];
                const uint64_t accumulated = (uint64_t(counters[12]) << 32) | counters[11];
                conoutf("PTGI eligible %" PRIu64 ", paths %" PRIu64 ", ClosestHit %" PRIu64 ", AnyHit %" PRIu64
                        ", mean path length %.2f (max %u), mean eligible spp %.2f",
                        work[0], work[1], work[2], work[3], double(work[4])/max(uint64_t(1), work[1]), counters[10],
                        double(accumulated)/max(uint64_t(1), work[0]));
                if(ptgitemporal) conoutf("PTGI reused history at %u of %" PRIu64 " eligible pixels", counters[13], work[0]);
            });
        }
    }
}
