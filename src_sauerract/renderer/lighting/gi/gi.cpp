#include "../../../engine/engine.h"
#include "../lights.h"
#include "../../profiler.h"
#include "../../raytracing/internal.h"
#include "../../renderer.h"
#include "../baking/worlddebug.h"
#include "../baking/lightmap.h"
#include "../lighting.h"
#include "gi.h"
#include "../probes/probes.h"

#include <inttypes.h>
#include <set>

namespace renderer
{
    namespace lighting
    {
        namespace gi
        {
            namespace
            {
                constexpr int GBUFFER_UNIT = 16, SKY_UNIT = 19, BASE_UNIT = 22;
                constexpr int ADAPTIVE_UNIT = 23;
                constexpr int INCIDENT_UNIT = 25;
                constexpr int STATS_BINDING = 13, STATS_WORDS = 36, SKY_ROWS = 32, SKY_COLUMNS = 64;
                constexpr size_t DISTRIBUTION_HEADER = sizeof(uint)*(STATS_WORDS + SKY_ROWS*(SKY_COLUMNS + 1));
                constexpr const char *shaderfile = "sauerract/config/glsl/raytracing/gi/render.cfg";

                struct Target
                {
                    GLuint texture = 0, auxiliary = 0, statistics = 0, fbo = 0;
                    GLenum auxiliaryattachment = GL_NONE, auxiliaryformat = GL_RGBA32F;
                    GLenum format = GL_RGBA32F;
                    int width = 0, height = 0;

                    void cleanup()
                    {
                        if(fbo) glDeleteFramebuffers_(1, &fbo);
                        if(texture) glDeleteTextures(1, &texture);
                        if(auxiliary) glDeleteTextures(1, &auxiliary);
                        if(statistics) glDeleteTextures(1, &statistics);
                        *this = {};
                    }

                    static void attach(GLuint &name, GLenum attachment, int w, int h, GLenum format = GL_RGBA32F)
                    {
                        glGenTextures(1, &name);
                        if(!name) return;
                        glBindTexture(GL_TEXTURE_RECTANGLE, name);
                        const GLenum channels = format == GL_R32F ? GL_RED : format == GL_RG32F ? GL_RG : GL_RGBA;
                        glTexImage2D(GL_TEXTURE_RECTANGLE, 0, format, w, h, 0, channels, GL_FLOAT, nullptr);
                        glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                        glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                        glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, attachment, GL_TEXTURE_RECTANGLE, name, 0);
                    }

                    bool setup(int w, int h, GLenum extra = GL_NONE, GLenum storage = GL_RGBA32F, GLenum extrastorage = GL_RGBA32F)
                    {
                        if(width == w && height == h && auxiliaryattachment == extra && format == storage && auxiliaryformat == extrastorage)
                            return fbo != 0;
                        cleanup();
                        glGenFramebuffers_(1, &fbo);
                        if(!fbo) return false;

                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
                        attach(texture, GL_COLOR_ATTACHMENT0, w, h, storage);
                        if(extra != GL_NONE)
                        {
                            attach(auxiliary, extra, w, h, extrastorage);
                            const GLenum attachments[] = { GL_COLOR_ATTACHMENT0, extra == GL_COLOR_ATTACHMENT1 ? extra : GL_NONE, extra };
                            glDrawBuffers_(extra == GL_COLOR_ATTACHMENT1 ? 2 : 3, attachments);
                        }
                        if(!texture || (extra != GL_NONE && !auxiliary) ||
                           glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                        {
                            cleanup();
                            return false;
                        }
                        width = w;
                        height = h;
                        auxiliaryattachment = extra;
                        auxiliaryformat = extrastorage;
                        format = storage;
                        return true;
                    }

                    bool setstatistics(bool enabled)
                    {
                        if(enabled == bool(statistics)) return true;
                        bind();
                        if(enabled)
                        {
                            attach(statistics, GL_COLOR_ATTACHMENT2, width, height);
                            return statistics && glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
                        }
                        glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_RECTANGLE, 0, 0);
                        const GLenum outputs[] = { GL_COLOR_ATTACHMENT0, auxiliaryattachment };
                        glDrawBuffers_(auxiliaryattachment == GL_COLOR_ATTACHMENT1 ? 2 : 1, outputs);
                        glDeleteTextures(1, &statistics);
                        statistics = 0;
                        return true;
                    }

                    void bind() const
                    {
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
                        glViewport(0, 0, width, height);
                    }

                    uint64_t bytes() const
                    {
                        const int extrabytes = auxiliary ? (auxiliaryformat == GL_RG32F ? 8 : 16) : 0;
                        return uint64_t(width)*height*((format == GL_R32F ? 4 : 16) + extrabytes + (statistics ? 16 : 0));
                    }
                };

                struct Textures
                {
                    GLenum target;
                    int first, count;
                    GLint names[raytracing::MATERIAL_TEXTURE_UNITS], samplers[raytracing::MATERIAL_TEXTURE_UNITS];

                    Textures(GLenum target, int first, int count) : target(target), first(first), count(count)
                    {
                        if(!count) return;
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
                        if(!count) return;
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
                    static constexpr GLenum tests[] = { GL_DEPTH_TEST, GL_STENCIL_TEST, GL_BLEND, GL_SCISSOR_TEST,
                                                         GL_CULL_FACE, GL_RASTERIZER_DISCARD };
                    GLboolean enabled[sizeof(tests)/sizeof(*tests)];
                    const int count;

                    explicit DrawState(bool bake = false) : count(bake ? sizeof(tests)/sizeof(*tests) : 4)
                    {
                        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
                        glGetIntegerv(GL_VIEWPORT, viewport);
                        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
                        glActiveTexture_(GL_TEXTURE0);
                        loopi(count)
                        {
                            enabled[i] = glIsEnabled(tests[i]);
                            if(enabled[i]) glDisable(tests[i]);
                        }
                    }

                    ~DrawState()
                    {
                        loopi(count) if(enabled[i]) glEnable(tests[i]);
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
                                                          raytracing::MATERIAL_BINDING, raytracing::REFLECTION_HANDLE_BINDING,
                                                          STATS_BINDING, STATIC_LIGHT_BINDING };
                    Range previous[sizeof(indices)/sizeof(*indices)];
                    GLint generic;
                    const bool bindless, stats, lights;

                    SceneBindings(bool bindless, bool stats, bool lights = false) : bindless(bindless), stats(stats), lights(lights)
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
                        return index < 3 || (index == 3 ? bindless : index == 4 ? stats : lights);
                    }
                };

                struct HistoryKey
                {
                    matrix4 view, projection;
                    uint scene, staticgeometry, materialcontent, statics, dynamics, atmosphere;
                    int animatedtime, width, height, nativewidth, nativeheight, samples, depth, bounces, validation;
                    bool packednormal, basereceiver, staticreference, checkerboard;
                    float skyrotation, roughness, specular;
                    vec2 sampleposition;

                    bool changingtransport(const HistoryKey &other) const
                    {
                        return scene != other.scene || dynamics != other.dynamics ||
                               animatedtime != other.animatedtime || skyrotation != other.skyrotation;
                    }

                    const char *invalidation(const HistoryKey &other, bool reproject) const
                    {
                        if(validation != other.validation) return "analytical validation mode";
                        if(width != other.width || height != other.height || nativewidth != other.nativewidth || nativeheight != other.nativeheight)
                            return "render dimensions";
                        if(validation) return validation == 3 && bounces != other.bounces ? "validation depth" : nullptr;
                        if(staticreference != other.staticreference) return "static reference mode";
                        if(checkerboard != other.checkerboard) return "checkerboard layout";
                        if(memcmp(projection.a.v, other.projection.a.v, sizeof(matrix4))) return "projection";
                        if(!reproject && memcmp(view.a.v, other.view.a.v, sizeof(matrix4))) return "camera";
                        if(staticgeometry != other.staticgeometry) return "static geometry";
                        if(materialcontent != other.materialcontent) return "traced material records";
                        if(statics != other.statics) return "static lights or sky source";
                        if(atmosphere != other.atmosphere) return "atmosphere";
                        if(!reproject)
                        {
                            if(scene != other.scene) return "dynamic scene geometry or pose";
                            if(dynamics != other.dynamics) return "dynamic light records";
                            if(animatedtime != other.animatedtime) return "animated traced material time";
                            if(skyrotation != other.skyrotation) return "sky rotation";
                        }
                        if(bounces != other.bounces) return "bounce depth";
                        if(samples != other.samples || depth != other.depth ||
                           packednormal != other.packednormal || basereceiver != other.basereceiver ||
                           roughness != other.roughness || specular != other.specular || !(sampleposition == other.sampleposition))
                            return "render or integrator settings";
                        return nullptr;
                    }
                };

                Target traces[2], history[2], resolved, diagnostic, upsampled, composed, variance;
                int lasttrace, lastparity;
                uint checkerboardframe;
                bool checkerboardvalid;
                matrix4 checkerboardprojection, checkerboardworld;
                SpatialBuffers spatial;
                int spatialwidth, spatialheight;
                bool spatialguided, momentsvalid;
                GLuint varianceseed, lastspatialfbo;
                HistoryKey previous;
                matrix4 previousprojection;
                bool historyvalid, statssubmitted, shaderaliases, bakealiases, diagnosticshaders;
                int historyindex;
                uint nextsample, nominalcount, paritysamples[2], resetcount;
                uint firstprofileframe, lastprofileframe, profilesubmitted, traceprofilecompleted, accumulateprofilecompleted;
                double traceprofilemillis, accumulateprofilemillis;
                const char *status = "disabled", *lastreset = "startup";
                bool resultvalid, diagnosticvalid, adaptivevalid;
                uint adaptiveframe;
                string failedtrace;

                void reset(const char *reason)
                {
                    lastreset = reason;
                    ++resetcount;
                    historyvalid = false;
                    momentsvalid = false;
                    lastspatialfbo = 0;
                    resultvalid = diagnosticvalid = adaptivevalid = false;
                    checkerboardvalid = false;
                    checkerboardframe = 0;
                    adaptiveframe = 0;
                    nominalcount = 0;
                    paritysamples[0] = paritysamples[1] = 0;
                    firstprofileframe = lastprofileframe = profilesubmitted = traceprofilecompleted = accumulateprofilecompleted = 0;
                    traceprofilemillis = accumulateprofilemillis = 0;
                    statssubmitted = false;
                }

                Shader *loadtrace(bool bindless, bool msaa, bool packed, bool base, bool stats, bool debug, bool importance, bool profile,
                                  bool adaptive, bool checkerboard, uint stack, bool &pending)
                {
                    defformatstring(name, "ptgi_trace_%d_%d_%d_%d_%d_%d_%d_%d_%d_%d_%d_%u", bindless, msaa, packed, base, stats, debug,
                                    importance, profile, adaptive, checkerboard, gdepthformat, stack);
                    if(!strcmp(failedtrace, name)) return nullptr;
                    Shader *program = queueshader(name, pending, "ptgitraceshader %s %d %d %d %d %d %u %d %d %d %d %d", name, bindless, msaa,
                                                   packed, base, stats, stack, debug, importance, profile, adaptive, checkerboard);
                    if(!pending && (!program || program == nullshader)) copystring(failedtrace, name);
                    return program;
                }

                bool capabledrawing(bool &bindless, bool &statistics, bool &importance)
                {
                    if(glslversion < 430 || !raytracing::supported() || !glBindSampler_ || !glDrawBuffers_) return false;
                    GLint units = 0, blocks = 0, bindings = 0;
                    glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
                    glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
                    glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                    bindless = blocks >= 7 && bindings > raytracing::REFLECTION_HANDLE_BINDING &&
                               SDL_GL_ExtensionSupported("GL_ARB_bindless_texture") && SDL_GL_ExtensionSupported("GL_NV_gpu_shader5");
                    statistics = bindings > STATS_BINDING && blocks >= (bindless ? 8 : 7);
                    importance = statistics && glMemoryBarrier_;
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
                    if(historyvalid || resultvalid || strcmp(status, reason)) reset(reason);
                    setstatus(reason);
                    return {};
                }

                void bindreceiver(const HistoryKey &key)
                {
                    LOCALPARAMF(giSamplePosition, key.sampleposition.x, key.sampleposition.y);
                    LOCALPARAMF(physicalMaterialScale, key.roughness, key.specular);
                }

                void bindtransport(GLuint program, bool bindless, bool statics, const LightStorage &storage)
                {
                    raytracing::bindscene(glGetUniformLocation_(program, "rtSceneBase"));
                    if(bindless) raytracing::bindbindlessmaterials();
                    else
                    {
                        raytracing::bindreflectionmaterials();
                        raytracing::bindreflectionbatch(glGetUniformLocation_(program, "rtMaterialRange"), 0);
                    }
                    raytracing::bindmaterialstate(glGetUniformLocation_(program, "rtTime"), glGetUniformLocation_(program, "rtLegacyScale"),
                                                  glGetUniformLocation_(program, "rtIgnoreIntersectionFlags"));
                    if(statics) glUniform1f_(glGetUniformLocation_(program, "rtTime"), 0.0f);
                    LOCALPARAMI(giSunSlot, storage.sunactive ? storage.sunslot : -1);
                    LOCALPARAMI(physicalLightCounts, storage.staticcount, statics ? 0 : storage.dynamiccount);
                    LOCALPARAMI(giStatic, statics);
                }

                void draw(profiling::Pass pass)
                {
                    const profiling::Scope timer(pass);
                    screenquad();
                }

                GLuint denoise(GLuint signal, GLuint guide, const HistoryKey &key, const OpaqueInputs &inputs, GLenum gtarget, Shader *estimate, Shader *filter,
                               int iterations, bool guided)
                {
                    const Textures normal(gtarget, 1, 1), reconstruction(GL_TEXTURE_RECTANGLE, 8, 5);
                    normal.bind(0, inputs.normal);
                    reconstruction.bind(2, guide);
                    if(estimate)
                    {
                        variance.bind();
                        reconstruction.bind(0, signal);
                        reconstruction.bind(1, 0);
                        reconstruction.bind(3, 0);
                        reconstruction.bind(4, 0);
                        estimate->set();
                        setdenoisegeometry(key.width, key.height, projmatrix, true);
                        LOCALPARAMI(physicalVarianceSignals, TEMPORAL_DIRECT);
                        LOCALPARAMI(physicalSpatialSeeds, filter && guided ? TEMPORAL_DIRECT : 0);
                        draw(profiling::GI_VARIANCE);
                        if(filter && guided) signal = spatial.radiance[0];
                    }
                    if(!filter) return signal;

                    filter->set();
                    setdenoisegeometry(key.width, key.height, projmatrix, true);
                    LOCALPARAMI(physicalSpatialGeometryOnly, !guided);
                    LOCALPARAMF(physicalSpatialTime, totalmillis*0.001f);
                    loopi(iterations)
                    {
                        const int destination = (i + 1) & 1;
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, spatial.fbo[destination]);
                        reconstruction.bind(0, signal);
                        reconstruction.bind(1, guided ? (i ? spatial.variance[destination ^ 1] : variance.texture) : 0);
                        LOCALPARAMI(physicalSpatialStep, 1 << i, 0);
                        draw(profiling::Pass(profiling::GI_SPATIAL_1 + i));
                        signal = spatial.radiance[destination];
                        lastspatialfbo = spatial.fbo[destination];
                    }
                    return signal;
                }

                struct Importance
                {
                    using Candidate = std::array<uint, 2>;
                    using Surface = std::tuple<uint, uint, uint>;
                    static_assert(sizeof(Candidate) == 8, "GI emitter key must match std430 uvec2");
                    std::vector<Candidate> candidates, staticcandidates;
                    std::set<Surface> staticsurfaces;
                    GLuint buffer = 0, buildprogram[2] = {};
                    Target skybuild;
                    size_t capacity = 0, blocklimit = 0;
                    uint leaves = 0, uploaded = 0, surfaces = 0;
                    uint scene = 0, geometry = 0;
                    uint64_t materials = 0;
                    uint skysource = 0, atmosphere = 0;
                    int skymillis = 0;
                    uint64_t dynamics = 0;
                    vec sundirection = vec(0);
                    float skyrotation = 0;
                    bool emitterdirty = true, skyvalid = false, staticonly = false;
                    bool attempted[2] = {};

                    void cleanup()
                    {
                        if(buffer) glDeleteBuffers_(1, &buffer);
                        loopi(2) if(buildprogram[i]) glDeleteProgram_(buildprogram[i]);
                        skybuild.cleanup();
                        *this = Importance();
                    }

                    static void collect(const raytracing::Scene &mesh, uint record, std::vector<Candidate> &entries,
                                        std::set<Surface> &groups)
                    {
                        if(mesh.triangles.empty()) return;
                        const auto &words = mesh.layouts[mesh.layout].words;
                        const uint frame = words[3] + 2;
                        for(uint i = 0; i < mesh.triangles.size(); ++i)
                        {
                            if(!raytracing::materialemissioncandidate(words[frame + 4*i + 3] >> 3)) continue;
                            const auto &triangle = mesh.triangles[i];
                            entries.push_back({ record, i });
                            groups.emplace(record, triangle.owner, triangle.surface);
                        }
                    }

                    void refresh(uint sceneversion, uint geometryversion, uint64_t materialversion, bool statics,
                                 profiling::Pass pass = profiling::GI_EMITTER_CANDIDATES_CPU)
                    {
                        const bool refreshstatic = geometry != geometryversion || materials != materialversion;
                        if(!refreshstatic && scene == sceneversion && staticonly == statics) return;
                        const raytracing::Update *published = raytracing::publishedgeometry();
                        if(!published)
                        {
                            uploaded = 0;
                            emitterdirty = true;
                            return;
                        }
                        const Uint64 start = profiling::recordingframe ? SDL_GetPerformanceCounter() : 0;
                        if(refreshstatic)
                        {
                            staticcandidates.clear();
                            staticsurfaces.clear();
                            if(published->staticworld) collect(published->staticworld->geometry, 2, staticcandidates, staticsurfaces);
                        }
                        std::vector<Candidate> next = staticcandidates;
                        std::set<Surface> groups;
                        uint64_t signature = 14695981039346656037ull;
                        if(!statics)
                        {
                            for(uint i = 0; i < published->instances.size(); ++i)
                            {
                                const raytracing::Instance &instance = published->instances[i];
                                const size_t first = next.size();
                                collect(instance.mesh->geometry, raytracing::SCENE_HEADER_WORDS + 32*i, next, groups);
                                if(first == next.size()) continue;
                                signature = (signature ^ instance.mesh->visibilitysignature)*1099511628211ull;
                                // Rigid translation has no effect on a model's UVs or its projected area.
                                loopj(12) if(j%4 != 3)
                                {
                                    uint bits;
                                    memcpy(&bits, &instance.forward[j], sizeof(bits));
                                    signature = (signature ^ bits)*1099511628211ull;
                                }
                            }
                        }
                        emitterdirty |= refreshstatic || next != candidates || signature != dynamics;
                        candidates.swap(next);
                        surfaces = uint(groups.size() + staticsurfaces.size());
                        scene = sceneversion;
                        geometry = geometryversion;
                        materials = materialversion;
                        staticonly = statics;
                        dynamics = signature;
                        if(start)
                            profiling::record(profiling::track(pass), pass,
                                              1000.0*(SDL_GetPerformanceCounter() - start)/SDL_GetPerformanceFrequency());
                    }

                    bool bind(bool emitters)
                    {
                        uint padded = 1;
                        size_t bytes = DISTRIBUTION_HEADER;
                        bool fits = emitters && !candidates.empty();
                        if(fits)
                        {
                            if(!blocklimit)
                            {
                                GLint64EXT limit = 0;
                                glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
                                blocklimit = size_t(limit);
                            }
                            while(padded < candidates.size() && size_t(padded)*2*sizeof(Candidate) < blocklimit) padded *= 2;
                            bytes += (candidates.size() + size_t(2)*padded)*sizeof(Candidate);
                            fits = padded >= candidates.size() && bytes <= blocklimit;
                            if(!fits) bytes = DISTRIBUTION_HEADER;
                        }
                        if(!buffer) glGenBuffers_(1, &buffer);
                        if(!buffer) return false;
                        if(bytes > capacity)
                        {
                            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer);
                            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
                                if(glerr) glerror(__FILE__, __LINE__, error);
                            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(bytes), nullptr, GL_DYNAMIC_DRAW);
                            if(glGetError() != GL_NO_ERROR)
                            {
                                if(capacity < DISTRIBUTION_HEADER) return false;
                                fits = false;
                            }
                            else
                            {
                                capacity = bytes;
                                emitterdirty = true;
                                skyvalid = false;
                            }
                        }
                        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, STATS_BINDING, buffer);
                        leaves = fits ? padded : 0;
                        return true;
                    }

                    void buildemitters(bool bindless, profiling::Pass pass = profiling::GI_EMITTER_DISTRIBUTION)
                    {
                        if(!leaves) return;
                        if(!emitterdirty) return;
                        uploaded = 0;
                        if(!glDispatchCompute_) return;
                        GLuint &program = buildprogram[bindless];
                        if(!attempted[bindless])
                        {
                            attempted[bindless] = true;
                            char *source = executestr(bindless ? "ptgiemitterbuildsource 1" : "ptgiemitterbuildsource 0");
                            if(source && *source)
                            {
                                const char *sources[] = { "#version 430\n", source };
                                program = compilecomputeprogram("PTGI emissive distribution", sources, 2);
                            }
                            delete[] source;
                        }
                        if(!program) return;
                        const profiling::Scope timer(pass);
                        GLint previous = 0;
                        glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
                        glUseProgram_(program);
                        raytracing::bindscene(glGetUniformLocation_(program, "rtSceneBase"));
                        if(bindless) raytracing::bindbindlessmaterials();
                        else raytracing::bindreflectionbatch(glGetUniformLocation_(program, "rtMaterialRange"), 0);
                        raytracing::bindmaterialstate(glGetUniformLocation_(program, "rtTime"), glGetUniformLocation_(program, "rtLegacyScale"),
                                                      glGetUniformLocation_(program, "rtIgnoreIntersectionFlags"));
                        glUniform1f_(glGetUniformLocation_(program, "rtTime"), 0.0f);
                        glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer);
                        glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                        glBufferSubData_(GL_SHADER_STORAGE_BUFFER, DISTRIBUTION_HEADER, candidates.size()*sizeof(Candidate), candidates.data());
                        glUniform2ui_(glGetUniformLocation_(program, "giEmitterLayout"), uint(candidates.size()), leaves);
                        const GLint leveluniform = glGetUniformLocation_(program, "giBuildLevel");
                        const GLint baseuniform = glGetUniformLocation_(program, "giBuildBase");
                        constexpr uint groupsize = 64, batch = 65535*groupsize;
                        for(uint level = leaves; level; level /= 2)
                        {
                            glUniform1ui_(leveluniform, level);
                            for(uint base = 0; base < level; base += batch)
                            {
                                glUniform1ui_(baseuniform, base);
                                glDispatchCompute_((min(batch, level - base) + groupsize - 1)/groupsize, 1, 1);
                            }
                            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                        }
                        glUseProgram_(GLuint(previous));
                        uploaded = uint(candidates.size());
                        emitterdirty = false;
                    }

                    bool buildsky(uint revision, float rotation, const SkyBindings &bindings, const Target &trace,
                                  profiling::Pass pass = profiling::GI_ENVIRONMENT_DISTRIBUTION, bool bake = false)
                    {
                        if(!revision) return false;
                        const uint source = skysourcerevision();
                        const vec sun = getdirectionallightdir();
                        const bool moved = sun.squaredist(sundirection) > 0.00121835f ||
                                           fabsf(remainderf(rotation - skyrotation, 2.0f*PI)) > 2.0f*RAD;
                        if(skyvalid && source == skysource && (!(moved || revision != atmosphere) || totalmillis - skymillis < 250))
                            return true;
                        Shader *shader = generateshader("ptgi_sky_distribution", "ptgiskybuildshader ptgi_sky_distribution");
                        if(!shader || shader == nullshader) return false;
                        if(trace.width < SKY_COLUMNS || trace.height < SKY_ROWS)
                        {
                            if(!skybuild.setup(SKY_COLUMNS, SKY_ROWS)) return false;
                            skybuild.bind();
                        }
                        else trace.bind();
                        const profiling::Scope timer(pass);
                        shader->set();
                        bindings.bind(true, bake);
                        glViewport(0, 0, SKY_COLUMNS, SKY_ROWS);
                        LOCALPARAMI(giSkyBuildStage, 0);
                        screenquad();
                        glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                        glViewport(0, 0, SKY_ROWS, 1);
                        LOCALPARAMI(giSkyBuildStage, 1);
                        screenquad();
                        glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                        LOCALPARAMI(giSkyBuildStage, 2);
                        screenquad();
                        glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                        skysource = source;
                        atmosphere = revision;
                        sundirection = sun;
                        skyrotation = rotation;
                        skymillis = totalmillis;
                        return skyvalid = true;
                    }
                } importance, bakeimportance;

                struct WorldHistory
                {
                    uint receiver, geometry, scene, material, statics, dynamics, sky, atmosphere;
                    int animatedtime, bounces, estimator, roulette, roulettestart, environment, emissive, signals, kernel, seed;
                    bool staticonly;
                    float rotation, roughness, specular;

                    auto key() const
                    {
                        return std::tie(receiver, geometry, scene, material, statics, dynamics, sky, atmosphere, animatedtime,
                                        bounces, estimator, roulette, roulettestart, environment, emissive, signals, kernel,
                                        seed, staticonly, rotation, roughness, specular);
                    }
                };

                struct WorldDebug
                {
                    Target history[2];
                    Importance importance;
                    WorldHistory previous = {};
                    int current = 0;
                    uint submitted = 0;
                    bool loaded = false;
                    const char *status = "";
                    string failedshader = {};

                    void cleanup()
                    {
                        loopi(2) history[i].cleanup();
                        importance.cleanup();
                        baking::cleanupworldread();
                        loaded = false;
                        submitted = 0;
                        status = "";
                        failedshader[0] = 0;
                    }

                    void setstatus(const char *next)
                    {
                        if(!strcmp(next, status)) return;
                        status = next;
                        if(*next) conoutf("GI world %s.", next);
                    }
                } worlddebug;

                bool loadaliases()
                {
                    if(!shaderaliases)
                    {
                        const int flags = identflags;
                        identflags &= ~IDF_PERSIST;
                        shaderaliases = execfile(shaderfile);
                        identflags = flags;
                    }
                    return shaderaliases;
                }

                bool loadbakealiases()
                {
                    if(!loadaliases()) return false;
                    if(bakealiases) return true;

                    // Older builds saved these aliases in config.cfg, including the old SSBO layout.
                    const int flags = identflags;
                    identflags &= ~IDF_PERSIST;
                    alias("lightmapbakeshaderabi", "");
                    const bool loaded = execfile("sauerract/config/glsl/raytracing/baking/skybake.cfg");
                    identflags = flags;
                    return bakealiases = loaded && !strcmp(getalias("lightmapbakeshaderabi"), "7");
                }

                void inspectpixel(int x, int y)
                {
                    const Target &raw = traces[lasttrace];
                    if(!resultvalid || x < 0 || x >= previous.width || y < 0 || y >= previous.height)
                    {
                        conoutf("PTGI pixel requires a rendered trace and coordinates in [0,%d) x [0,%d).", previous.width, previous.height);
                        return;
                    }

                    // Explicit inspection of the full-precision trace grid before display conversion.
                    GLint framebuffer, packbuffer;
                    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &framebuffer);
                    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packbuffer);
                    glBindBuffer_(GL_PIXEL_PACK_BUFFER, 0);
                    const GLenum packsettings[] = { GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS, GL_PACK_SWAP_BYTES };
                    GLint previouspack[sizeof(packsettings)/sizeof(*packsettings)];
                    loopi(sizeof(packsettings)/sizeof(*packsettings))
                    {
                        glGetIntegerv(packsettings[i], &previouspack[i]);
                        glPixelStorei(packsettings[i], 0);
                    }
                    const auto inspect = [&](const char *label, GLuint fbo, GLenum attachment, int samplex)
                    {
                        GLfloat value[4];
                        glBindFramebuffer_(GL_READ_FRAMEBUFFER, fbo);
                        glReadBuffer(attachment);
                        glReadPixels(samplex, y, 1, 1, GL_RGBA, GL_FLOAT, value);
                        conoutf("PTGI %s (%d, %d): RGB %.9g %.9g %.9g, alpha %.9g", label, x, y, value[0], value[1], value[2], value[3]);
                        glReadBuffer(GL_COLOR_ATTACHMENT0);
                    };
                    if(!previous.checkerboard || (x & 1) == ((y & 1) ^ lastparity))
                        inspect("raw", raw.fbo, GL_COLOR_ATTACHMENT0, previous.checkerboard ? x/2 : x);
                    else conoutf("PTGI raw (%d, %d): inactive checkerboard parity", x, y);
                    if(historyvalid) inspect("accumulated", history[historyindex].fbo, GL_COLOR_ATTACHMENT0, x);
                    if(previous.checkerboard && resolved.fbo) inspect("checkerboard resolve", resolved.fbo, GL_COLOR_ATTACHMENT0, x);
                    if(lastspatialfbo) inspect("spatial", lastspatialfbo, GL_COLOR_ATTACHMENT0, x);
                    const Target &guide = momentsvalid ? history[historyindex] : previous.checkerboard ? resolved : raw;
                    if(guide.statistics) inspect("SVGF (depth, mean, mean square, signed frames)", guide.fbo, GL_COLOR_ATTACHMENT2, x);
                    if(adaptivevalid) inspect("adaptive (M2, positives, peak, converged)", history[historyindex].fbo, GL_COLOR_ATTACHMENT1, x);
                    if(diagnosticvalid) inspect("diagnostic", diagnostic.fbo, GL_COLOR_ATTACHMENT0, x);
                    loopi(sizeof(packsettings)/sizeof(*packsettings)) glPixelStorei(packsettings[i], previouspack[i]);
                    glBindBuffer_(GL_PIXEL_PACK_BUFFER, packbuffer);
                    glBindFramebuffer_(GL_READ_FRAMEBUFFER, framebuffer);
                }
            }

            namespace { void cleanuprealtime(); }

            VARFP(ptgi, 0, 0, 1, { if(!ptgi) cleanuprealtime(); request(raytracedlighting != 0); });
            VARP(ptgibounces, 1, 4, 16);
            VARP(ptgisamples, 1, 1, 64);
            FVARP(ptgiresolution, 0.25f, 0.25f, 1.0f);
            VARFP(gicheckerboard, 0, 0, 1, reset("checkerboard configuration changed"));
            VARFP(ptgiaccumulate, 0, 1, 1, reset("progressive accumulation changed"));
            VARFP(ptgitemporal, 0, 0, 1, reset("temporal accumulation changed"));
            VARFP(ptgitemporalframes, 1, 128, 128, { if(ptgitemporal) reset("temporal history limit changed"); });
            VARP(gispatial, 0, 1, 1);
            VARP(gispatialiterations, 1, 5, 6);
            VARP(givariance, 0, 1, 1);
            FVARP(ptgiintensity, 0.0f, 1.0f, 16.0f);
            VARFP(gienvimportance, 0, 1, 1, reset("environment importance sampling changed"));
            VARFP(giemissiveimportance, 0, 1, 1, reset("emissive importance sampling changed"));
            VARFP(girussianroulette, 0, 1, 1, reset("Russian roulette changed"));
            VARFP(girussianroulettestart, 1, 3, 16, { if(girussianroulette) reset("Russian roulette start changed"); });
            VARFP(giadaptive, 0, 0, 1, reset("adaptive sampling changed"));
            VARFP(giadaptiveminsamples, 2, 64, 16777216, { if(giadaptive) reset("adaptive minimum samples changed"); });
            FVARFP(giadaptivethreshold, 0.0f, 0.02f, 1.0f, { if(giadaptive) reset("adaptive relative threshold changed"); });
            FVARFP(giadaptiveabsthreshold, 0.0f, 0.0001f, 16.0f, { if(giadaptive) reset("adaptive absolute threshold changed"); });
            VARP(ptgidebug, 0, 0, 50);
            VAR(ptgidebugbounce, 0, 1, 16);
            VAR(ptgidebugsource, 0, 0, 5);
            VAR(ptgivalidate, 0, 0, 4);
            VARF(ptgiestimator, 0, 0, 2, reset("GI estimator changed"));
            VARF(ptgiprofile, 0, 0, 5, reset("GI profiling comparison changed"));
            VAR(ptgistatic, 0, 0, 1);
            VAR(ptgitargetspp, 0, 0, 16777216);
            VARF(ptgistats, 0, 0, 1,
            {
                if(ptgistats) conoutf("PTGI counters enabled for the next trace. Use ptgireport to read them.");
            });

            ICOMMAND(gireset, "", (),
            {
                failedtrace[0] = 0;
                nextsample = 0;
                reset("manual reset");
            });

            bool enabled()
            {
                return !probes::active() && !baking::lightmapautomaticdisplay() && (ptgi || probes::fallbackenabled());
            }

            bool environmentimportance()
            {
                return (baking::gibakeenvironmentimportance &&
                        (baking::lightmapbakerunning(baking::INDIRECT_BAKE) || baking::lightmapbakeautomatic(baking::INDIRECT_BAKE))) ||
                       (gienvimportance && (enabled() || baking::lightmapbakerunning(baking::SKY_BAKE) ||
                                           baking::lightmapbakeautomatic(baking::SKY_BAKE) ||
                                           (baking::giworlddebug && baking::worldreceiver.selected && (baking::giworldsignals & 1))));
            }

            void recordprogressiveprofile(unsigned int frame, double milliseconds, bool accumulation)
            {
                if(!firstprofileframe || frame < firstprofileframe || frame > lastprofileframe) return;
                if(accumulation)
                {
                    accumulateprofilemillis += milliseconds;
                    ++accumulateprofilecompleted;
                }
                else
                {
                    traceprofilemillis += milliseconds;
                    ++traceprofilecompleted;
                }
            }

            void request(bool physical)
            {
                raytracing::require(raytracing::DIFFUSE_GI, physical && (enabled() || baking::giworlddebug));
            }

            namespace
            {
                void cleanuprealtime()
                {
                    loopi(2) traces[i].cleanup();
                    resolved.cleanup();
                    loopi(2) history[i].cleanup();
                    diagnostic.cleanup();
                    upsampled.cleanup();
                    composed.cleanup();
                    variance.cleanup();
                    varianceseed = 0;
                    if(spatial.fbo[0] || spatial.failed) spatial.cleanup();
                    spatialwidth = spatialheight = 0;
                    importance.cleanup();
                    status = "disabled";
                    failedtrace[0] = 0;
                    diagnosticshaders = false;
                    nextsample = 0;
                    reset("GI cleanup");
                }
            }

            void deactivate()
            {
                request(false);
                cleanuprealtime();
                worlddebug.cleanup();
            }

            void cleanup()
            {
                deactivate();
                bakeimportance.cleanup();
                shaderaliases = bakealiases = false;
            }

            void worlddebugchanged()
            {
                if(!baking::giworlddebug) worlddebug.cleanup();
                request(raytracedlighting != 0);
            }

            bool preparelightmapbakeshaders()
            {
                return loadbakealiases();
            }

            void renderlightmapbaketrace(baking::BakeSignal signal, const baking::BakeEnvironment &key, const LightStorage &storage, bool sparse)
            {
                using namespace baking;
                const bool indirect = signal == INDIRECT_BAKE;
                const bool usesky = indirect ? key.intensity > 0.0f : bakeskyactive();
                GLint blocks, bindings, combined;
                glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
                glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined);
                const int baseblocks = indirect ? 6 : 5;
                if(blocks < baseblocks || bindings <= raytracing::MATERIAL_BINDING || combined <= SKY_UNIT + 2)
                {
                    lightmapbakewaiting(signal, "exceeds the GPU's shader storage or texture binding limits");
                    return;
                }

                const int coverage = indirect ? 0 : raytracing::preparevisibilitycoverage();
                const int slots = indirect ? raytracing::MATERIAL_TEXTURE_UNITS :
                                  coverage <= 0 ? 0 : coverage <= 4 ? 4 : coverage <= 8 ? 8 : raytracing::MATERIAL_TEXTURE_UNITS;
                const bool bindless = (indirect || coverage < 0 || hwtexunits < slots + 2) &&
                                      blocks >= baseblocks + 1 && bindings > raytracing::REFLECTION_HANDLE_BINDING &&
                                      SDL_GL_ExtensionSupported("GL_ARB_bindless_texture") && SDL_GL_ExtensionSupported("GL_NV_gpu_shader5") &&
                                      raytracing::preparebindlessmaterials();
                if(!bindless && (coverage < 0 || hwtexunits < slots + 2 || (indirect && raytracing::preparereflectionbatches() != 1)))
                {
                    lightmapbakewaiting(signal, "requires bindless texture access for this material set");
                    return;
                }

                const bool environment = indirect ? gibakeenvironmentimportance : gienvimportance;
                const bool emitters = indirect && gibakeemissiveimportance;
                const bool atmosphere = usesky && key.atmosphere && environment;
                const bool distribution = (atmosphere || emitters) && bindings > STATS_BINDING && blocks >= baseblocks + 1 + int(bindless);
                if(!loadbakealiases())
                {
                    lightmapbakewaiting(signal, "could not load its shader definitions");
                    return;
                }
                const uint stack = max(64u, raytracing::traversalstackwords());
                const int materialmode = bindless ? -1 : slots;
                const bool stats = indirect && (gibakestats || (sparse && lightmapvisibilitystats));
                const bool raydiagnostics = lightmapraydiagnostics != 0;
                defformatstring(name, "lightmap_bake_%d_%d_%u_%d_%d_%d_%d", indirect, materialmode + 1, stack, distribution, stats, raydiagnostics,
                                sparse);
                bool pending = false;
                Shader *trace = queueshader(name, pending, "skybaketraceshader %s %d %u %d %d %d %d %d",
                                           name, materialmode, stack, distribution, indirect, stats, raydiagnostics, sparse);
                if(!trace || trace == nullshader)
                {
                    lightmapbakewaiting(signal, pending ? "is preparing the trace shader" : "could not compile the trace shader");
                    return;
                }

                const DrawState drawstate(true);
                const Textures materials(GL_TEXTURE_2D, 0, bindless ? 0 : slots);
                const Textures scratch(GL_TEXTURE_RECTANGLE, 0, 1);
                const SceneBindings scene(bindless, distribution, indirect);
                const SkyBindings sky(usesky, SKY_UNIT, false);
                if(distribution)
                {
                    if(emitters) bakeimportance.refresh(0, key.geometry, key.materials, true, profiling::GIBAKE_EMITTER_CANDIDATES);
                    if(!bakeimportance.bind(emitters))
                    {
                        lightmapbakewaiting(signal, "could not allocate proposal storage");
                        return;
                    }
                    if(emitters && bakeimportance.leaves)
                    {
                        if(!bindless) raytracing::bindreflectionmaterials();
                        bakeimportance.buildemitters(bindless, sparse ? profiling::LIGHTMAP_VISIBLE_EMITTER : profiling::GIBAKE_EMITTER);
                    }
                }
                const Target unused;
                const profiling::Pass skyprofile = sparse ? profiling::LIGHTMAP_VISIBLE_ENVIRONMENT :
                                                   indirect ? profiling::GIBAKE_ENVIRONMENT : profiling::SKYBAKE_ENVIRONMENT;
                const bool proposal = distribution && atmosphere &&
                                      bakeimportance.buildsky(key.atmosphere, key.rotation, sky, unused, skyprofile, true);
                glActiveTexture_(GL_TEXTURE0);
                trace->set();
                const GLuint program = trace->program;
                if(indirect)
                {
                    glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, STATIC_LIGHT_BINDING, storage.staticbuffer);
                    bindtransport(program, bindless, true, storage);
                    LOCALPARAMI(giBakePath, key.bounces, gibakerussianroulette);
                    if(distribution)
                        glUniform2ui_(glGetUniformLocation_(program, "giEmitterLayout"),
                                      emitters && bakeimportance.leaves ? bakeimportance.uploaded : 0u, bakeimportance.leaves);
                }
                else
                {
                    raytracing::bindscene(glGetUniformLocation_(program, "rtSceneBase"));
                    if(bindless)
                    {
                        raytracing::bindbindlessmaterials();
                        raytracing::bindmaterialstate(glGetUniformLocation_(program, "rtTime"), glGetUniformLocation_(program, "rtLegacyScale"),
                                                      glGetUniformLocation_(program, "rtIgnoreIntersectionFlags"));
                    }
                    else raytracing::bindvisibilitycoverage(program, 0);
                    glUniform1f_(glGetUniformLocation_(program, "rtTime"), 0.0f);
                    LOCALPARAMI(giStatic, 1);
                }
                LOCALPARAMI(giEnvironmentImportance, environment);
                LOCALPARAMI(giAtmosphereDistribution, proposal);
                sky.bind(environment, true, indirect);
                lightmapbakebatch(signal, *trace, sparse);
            }

            const char *renderprobebaketrace(bool assisted, const LightStorage &storage)
            {
                if(!raytracing::prepare() || raytracing::scenepending() || !raytracing::preparereflectionmaterials())
                    return "waiting for the static scene and materials";
                if(!loadaliases()) return "could not load shared GI shader definitions";
                GLint blocks, bindings, combined;
                glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
                glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined);
                const int required = assisted ? 8 : 6;
                if(blocks < required || bindings <= raytracing::MATERIAL_BINDING || combined <= (assisted ? 22 : 21))
                    return "exceeds shader storage or texture binding limits";

                const int slots = raytracing::MATERIAL_TEXTURE_UNITS;
                const bool bindless = blocks > required && bindings > raytracing::REFLECTION_HANDLE_BINDING &&
                                      SDL_GL_ExtensionSupported("GL_ARB_bindless_texture") && SDL_GL_ExtensionSupported("GL_NV_gpu_shader5") &&
                                      raytracing::preparebindlessmaterials();
                if(!bindless && (hwtexunits < slots + 2 + int(assisted) || raytracing::preparereflectionbatches() != 1))
                    return "requires bindless texture access for this material set";
                const uint stack = max(64u, raytracing::traversalstackwords());
                const int materialmode = bindless ? -1 : slots;
                defformatstring(name, "probe_bake_%d_%u_%d", materialmode + 1, stack, assisted);
                bool pending = false;
                Shader *trace = queueshader(name, pending, "exec sauerract/config/glsl/lighting/probes/sample.cfg; "
                                            "exec sauerract/config/glsl/raytracing/baking/probes.cfg; probebakeshader %s %d %u %d",
                                            name, materialmode, stack, assisted);
                if(!trace || trace == nullshader) return pending ? "preparing the probe trace shader" : "could not load the probe trace shader";

                const DrawState drawstate(true);
                const Textures materials(GL_TEXTURE_2D, 0, bindless ? 0 : slots);
                const SceneBindings scene(bindless, false, true);
                const SkyBindings sky(gibakeskyintensity() > 0.0f, SKY_UNIT, false);
                trace->set();
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, STATIC_LIGHT_BINDING, storage.staticbuffer);
                bindtransport(trace->program, bindless, true, storage);
                LOCALPARAMI(giEnvironmentImportance, 0);
                sky.bind(false, true, true);
                probes::batch();
                return nullptr;
            }

            void releaselightmapbakeproposals()
            {
                if(bakeimportance.buffer) bakeimportance.cleanup();
            }

            unsigned long long lightmapbakeproposalbytes()
            {
                return bakeimportance.capacity + bakeimportance.skybuild.bytes();
            }

            void renderworlddebug(const LightStorage &storage)
            {
                using namespace baking;
                if(!giworlddebug || drawtex) return;
                finishworldread();
                if(!worldreceiver.selected)
                {
                    worlddebug.submitted = 0;
                    worlddebug.setstatus("receiver is unset. Use giworldpick or giworldset");
                    return;
                }
                if(editmode && fullbright)
                {
                    worlddebug.setstatus("waits for fullbright 0");
                    return;
                }
                if(!raytracing::prepare() || raytracing::scenepending())
                {
                    worlddebug.setstatus("waits for the traced scene");
                    return;
                }
                if(!raytracing::preparereflectionmaterials())
                {
                    worlddebug.setstatus("waits for traced materials");
                    return;
                }

                const bool indirect = (giworldsignals & 1) != 0, staticonly = giworldstatic != 0;
                const float rotation = skyactive() ? getskyboxrotation() : 0;
                WorldHistory key = {};
                key.receiver = worldreceiver.revision;
                key.geometry = raytracing::staticgeneration();
                key.scene = staticonly ? 0 : raytracing::generation();
                key.material = raytracing::tracedmaterialcontentgeneration();
                lightstoragerevisions(key.statics, key.dynamics);
                if(staticonly) key.dynamics = 0;
                key.sky = skysourcerevision();
                key.atmosphere = skyatmosphererevision();
                key.animatedtime = !staticonly && raytracing::animatedtracedmaterials() ? lastmillis : 0;
                key.bounces = ptgibounces;
                key.estimator = ptgiestimator;
                key.roulette = girussianroulette;
                key.roulettestart = girussianroulettestart;
                key.environment = gienvimportance;
                key.emissive = giemissiveimportance;
                key.signals = giworldsignals;
                key.kernel = giworldkernel;
                key.seed = giworldseed;
                key.staticonly = staticonly;
                key.rotation = rotation;
                key.roughness = pbrroughnessscale;
                key.specular = pbrspecularscale;
                if(worlddebug.previous.key() != key.key())
                {
                    worlddebug.submitted = 0;
                    worlddebug.previous = key;
                }
                const uint remaining = uint(giworldtarget) - min(uint(giworldtarget), worlddebug.submitted);
                const int samples = min(giworldsamples, int(remaining));
                if(!samples)
                {
                    worlddebug.setstatus("");
                    if(worlddebug.submitted) readworldresult(worlddebug.history[worlddebug.current].fbo, worlddebug.submitted);
                    return;
                }
                bool bindless, stats, distribution;
                if(!capabledrawing(bindless, stats, distribution))
                {
                    worlddebug.setstatus("requires the OpenGL PTGI capabilities");
                    return;
                }
                bindless = bindless && raytracing::preparebindlessmaterials();
                if(!bindless && (hwtexunits < 23 || raytracing::preparereflectionbatches() != 1))
                {
                    worlddebug.setstatus("requires bindless texture access for this material set");
                    return;
                }
                if(loadaliases() && !worlddebug.loaded)
                    worlddebug.loaded = execfile("sauerract/config/glsl/raytracing/baking/worlddebug.cfg");
                if(!worlddebug.loaded)
                {
                    worlddebug.setstatus("shader definitions unavailable");
                    return;
                }
                const uint stack = max(64u, raytracing::traversalstackwords());
                defformatstring(name, "giworld_trace_%d_%u_%d", bindless, stack, distribution);
                if(!strcmp(worlddebug.failedshader, name)) return;
                bool pending = false;
                Shader *trace = queueshader(name, pending, "giworldtraceshader %s %d %u %d", name, bindless, stack, distribution);
                if(pending)
                {
                    worlddebug.setstatus("waits for the validation shader");
                    return;
                }
                if(!trace || trace == nullshader)
                {
                    copystring(worlddebug.failedshader, name);
                    worlddebug.setstatus("validation shader failed");
                    return;
                }

                const int next = worlddebug.current ^ 1;
                Target &target = worlddebug.history[next];
                const Target &previous = worlddebug.history[worlddebug.current];
                const DrawState drawstate;
                const Textures materials(GL_TEXTURE_2D, 0, bindless ? 0 : raytracing::MATERIAL_TEXTURE_UNITS);
                const Textures allocation(GL_TEXTURE_RECTANGLE, 0, 1);
                const Textures historytextures(GL_TEXTURE_RECTANGLE, ADAPTIVE_UNIT, 2);
                const SceneBindings scene(bindless, distribution);
                const SkyBindings sky(skyactive(), SKY_UNIT, false);
                if(!target.setup(1, 1, GL_COLOR_ATTACHMENT1))
                {
                    worlddebug.setstatus("could not allocate HDR history");
                    return;
                }
                Importance &proposals = worlddebug.importance;
                const bool emitters = distribution && indirect && giemissiveimportance;
                if(emitters) proposals.refresh(key.scene, key.geometry, key.material, staticonly, profiling::GI_WORLD_EMITTER_CANDIDATES);
                if(distribution && !proposals.bind(emitters))
                {
                    worlddebug.setstatus("could not allocate proposal storage");
                    return;
                }
                if(emitters && proposals.leaves)
                {
                    if(!bindless) raytracing::bindreflectionmaterials();
                    proposals.buildemitters(bindless, profiling::GI_WORLD_EMITTER);
                }
                const bool atmosphere = distribution && indirect && gienvimportance &&
                                        proposals.buildsky(key.atmosphere, rotation, sky, target, profiling::GI_WORLD_ENVIRONMENT);
                target.bind();
                trace->set();
                const GLuint program = trace->program;
                bindtransport(program, bindless, staticonly, storage);
                sky.bind(gienvimportance != 0);
                LOCALPARAMI(giEnvironmentImportance, gienvimportance);
                LOCALPARAMI(giAtmosphereDistribution, atmosphere);
                LOCALPARAMI(giEstimator, ptgiestimator);
                LOCALPARAMI(giRoulette, girussianroulette, girussianroulettestart);
                if(distribution)
                    glUniform2ui_(glGetUniformLocation_(program, "giEmitterLayout"), emitters && proposals.leaves ? proposals.uploaded : 0u,
                                  proposals.leaves);
                LOCALPARAM(giWorldPosition, worldreceiver.position);
                LOCALPARAM(giWorldNg, worldreceiver.geometric);
                LOCALPARAM(giWorldNormal, worldreceiver.shading);
                LOCALPARAMI(giWorldSettings, samples, ptgibounces, giworldsignals, giworldkernel);
                LOCALPARAMI(giWorldSeed, giworldseed);
                LOCALPARAMI(giWorldHistoryValid, worlddebug.submitted != 0);
                historytextures.bind(0, previous.texture);
                historytextures.bind(1, previous.auxiliary);
                glUniform1ui_(glGetUniformLocation_(program, "giSampleBase"), worlddebug.submitted);
                draw(profiling::GI_WORLD_TRACE);
                worlddebug.submitted += uint(samples);
                worlddebug.current = next;
                worlddebug.setstatus("");
                readworldresult(target.fbo, worlddebug.submitted);
            }

            void drawworlddebug(int width, int height)
            {
                using namespace baking;
                if(!giworlddebug || !worldreceiver.selected || !worlddebug.submitted || worlddebug.previous.receiver != worldreceiver.revision ||
                   worlddebug.previous.signals != giworldsignals || !physical() || (editmode && fullbright)) return;
                const Target &target = worlddebug.history[worlddebug.current];
                const float size = min(width, height)*0.12f, x = width - size - 20, y = 20;
                {
                    const DrawState drawstate;
                    const Textures textures(GL_TEXTURE_RECTANGLE, 0, 2);
                    if(!setdebugshader("giworldhud")) return;
                    textures.bind(0, target.texture);
                    textures.bind(1, target.auxiliary);
                    LOCALPARAMI(giWorldDisplay, giworlddebug);
                    LOCALPARAM(giWorldDisplayNormal, giworlddebug == 5 ? worldreceiver.geometric : worldreceiver.shading);
                    LOCALPARAMF(giWorldGain, giworldgain);
                    const profiling::Scope timer(profiling::GI_WORLD_HUD);
                    hudquad(x, y, size, size);
                }
                resethudshader();
                const char *names[] = { "", "Sky", "Indirect GI", "Sky + indirect GI", "Shading normal", "Geometric normal" };
                defformatstring(count, "%u samples", worlddebug.submitted);
                const char *label = names[giworlddebug];
                const float left = min(x, float(width - max(text_width(label), text_width(count)) - 20));
                draw_textf("%s", left, y + size, label);
                draw_textf("%s", left, y + size + FONTH, count);
            }

            void bindparams(const Result &result)
            {
                LOCALPARAMI(physicalGIState, result.texture != 0, result.debug);
            }

            Result render(const OpaqueInputs &inputs, int samples)
            {
                if(!enabled()) return {};
                lastspatialfbo = 0;
                if(editmode && fullbright) return unavailable("fullbright");
                if(!raytracing::prepare() || raytracing::scenepending()) return unavailable("waiting for the traced scene");

                bool bindless, statsSupported, distribution;
                if(!capabledrawing(bindless, statsSupported, distribution)) return unavailable("OpenGL GI limits unavailable");
                if(!raytracing::preparereflectionmaterials()) return unavailable("waiting for traced materials");
                bindless = bindless && raytracing::preparebindlessmaterials();
                // A single conventional batch still sees the entire traced scene.
                if(!bindless && (hwtexunits < 23 || raytracing::preparereflectionbatches() != 1))
                    return unavailable("this material set requires bindless texture access");

                const bool comparison = ptgiprofile && !ptgivalidate;
                const int display = comparison ? 2 : ptgivalidate && ptgidebug != 11 ? 3 : ptgidebug;
                const bool pathdebug = (display >= 4 && display <= 10) || (display >= 12 && display <= 27);
                const bool countdebug = display == 11, adaptivedebug = display >= 28 && display <= 30;
                const bool momentdebug = display >= 31 && display <= 34;
                const bool spatialdebug = display >= 35 && display <= 41;
                const bool checkerboarddebug = display >= 42;
                const bool debugtrace = pathdebug || ptgivalidate;
                statsSupported = statsSupported && glMemoryBarrier_ && glGetBufferSubData_;
                const bool stats = ptgistats && statsSupported && !comparison && !checkerboarddebug;
                const bool msaa = samples > 0;
                const LightStorage storage = lightstorage();
                HistoryKey key = {};
                key.view = cammatrix;
                key.projection = nojittermatrix;
                key.scene = ptgistatic ? 0 : raytracing::generation();
                key.staticgeometry = raytracing::staticgeneration();
                key.materialcontent = raytracing::tracedmaterialcontentgeneration();
                lightstoragerevisions(key.statics, key.dynamics);
                if(ptgistatic) key.dynamics = 0;
                key.atmosphere = skyatmosphererevision();
                key.animatedtime = !ptgistatic && raytracing::animatedtracedmaterials() ? lastmillis : 0;
                key.width = max(1, int(ceilf(vieww*ptgiresolution)));
                key.height = max(1, int(ceilf(viewh*ptgiresolution)));
                key.nativewidth = vieww;
                key.nativeheight = viewh;
                key.samples = samples;
                key.depth = gdepthformat;
                key.bounces = ptgibounces;
                key.validation = ptgivalidate;
                key.packednormal = usepacknorm();
                key.basereceiver = inputs.shadowoffset != 0;
                key.staticreference = ptgistatic != 0;
                key.skyrotation = skyactive() ? getskyboxrotation() : 0;
                key.roughness = pbrroughnessscale;
                key.specular = pbrspecularscale;
                key.sampleposition = msaa && msaapositions.length() ? msaapositions[0] : vec2(0.5f, 0.5f);

                const bool temporal = ptgitemporal && !ptgistatic && !ptgivalidate && !comparison;
                const bool usehistory = !comparison && (temporal || ptgiaccumulate);
                const bool adaptive = giadaptive && usehistory && !temporal && !ptgivalidate;
                const bool checkerboard = gicheckerboard && !ptgistatic && !ptgivalidate && !comparison && !pathdebug && display != 2;
                if(checkerboarddebug && !checkerboard) return unavailable("checkerboard debug requires active GI checkerboard");
                key.checkerboard = checkerboard;
                const bool reconstruct = !ptgistatic && !ptgivalidate && !comparison && (temporal || !usehistory);
                const bool wantsfilter = reconstruct && gispatial && (display <= 1 || spatialdebug);
                const bool wantsvariance = (wantsfilter && givariance) || (reconstruct && display == 31);
                const bool trackmoments = reconstruct && temporal && gispatial;
                if(adaptive && hwtexunits < (bindless ? 9 : 25)) return unavailable("adaptive sampling texture units unavailable");
                if(historyvalid || checkerboardvalid)
                    if(const char *reason = key.invalidation(previous, temporal || checkerboardvalid)) reset(reason);
                const bool hadhistory = historyvalid;
                const bool changing = temporal && hadhistory && key.changingtransport(previous);
                const bool complementary = checkerboardvalid && !key.changingtransport(previous);
                const int parity = int(checkerboardframe & 1u);
                const int traceindex = checkerboard && !usehistory ? parity : 0;
                Target &raw = traces[traceindex];
                const Target &previousraw = traces[traceindex ^ 1];
                const bool reduced = key.width != vieww || key.height != viewh;
                const GLenum gtarget = msaa ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;

                if(!loadaliases()) return unavailable("GI shaders unavailable");
                if((debugtrace || countdebug || adaptivedebug || momentdebug) && !diagnosticshaders)
                {
                    diagnosticshaders = execfile("sauerract/config/glsl/raytracing/gi/debug.cfg");
                    if(!diagnosticshaders) return unavailable("GI diagnostic shaders unavailable");
                }
                bool pending = false;
                Shader *trace = loadtrace(bindless, msaa, key.packednormal, key.basereceiver, stats, debugtrace, distribution, comparison, adaptive,
                                          checkerboard, max(64u, raytracing::traversalstackwords()), pending);
                if(pending)
                {
                    setstatus("waiting for GI trace shader");
                    return {};
                }
                if(!trace || trace == nullshader) return unavailable("GI trace shader failed");
                Shader *accumulate = nullptr, *upsample = nullptr, *compose = nullptr, *count = nullptr, *moments = nullptr;
                if(temporal)
                {
                    defformatstring(name, "ptgi_temporal_%d_%d_%d_%d_%d", msaa, gdepthformat, key.packednormal, stats, checkerboard);
                    accumulate = generateshader(name, "ptgitemporalshader %s %d %d %d %d", name, msaa, key.packednormal, stats, checkerboard);
                }
                else if(usehistory)
                {
                    defformatstring(name, "ptgi_accumulate_%d_%d_%d", stats, adaptive, checkerboard);
                    accumulate = generateshader(name, "ptgiaccumulateshader %s %d %d %d", name, stats, adaptive, checkerboard);
                }
                Shader *checker = nullptr;
                if(checkerboard)
                {
                    defformatstring(name, "ptgi_checkerboard_%d_%d_%d_%d_%d", msaa, gdepthformat, key.packednormal, stats, checkerboarddebug);
                    checker = generateshader(name, "ptgicheckerboardshader %s %d %d %d %d", name, msaa, key.packednormal, stats, checkerboarddebug);
                    if(!checker || checker == nullshader) return unavailable("GI checkerboard shader failed");
                }
                if(reduced && !(checker && checkerboarddebug))
                {
                    defformatstring(name, "ptgi_upsample_%d_%d", msaa, gdepthformat);
                    upsample = generateshader(name, "ptgiupsampleshader %s %d", name, msaa);
                }
                if(display <= 1)
                {
                    const uint stack = max(64u, raytracing::traversalstackwords());
                    defformatstring(name, "ptgi_compose_%d_%d_%d_%d_%d_%u", msaa, gdepthformat, key.packednormal, bindless, key.basereceiver, stack);
                    compose = queueshader(name, pending, "ptgicomposeshader %s %d %d %d %d %u", name, msaa, key.packednormal, bindless,
                                          key.basereceiver, stack);
                    if(pending)
                    {
                        setstatus("waiting for GI composition shader");
                        return {};
                    }
                }
                if(countdebug) count = generateshader("ptgi_count", "ptgicountshader ptgi_count");
                if(adaptivedebug) count = generateshader("ptgi_adaptive_debug", "ptgiadaptivedebugshader ptgi_adaptive_debug");
                if(momentdebug) moments = generateshader("ptgi_moments_debug", "ptgimomentsdebugshader ptgi_moments_debug");
                if(moments == nullshader) moments = nullptr;
                const DirectLayout layout = { msaa ? RESOLVE : SINGLE, gdepthformat, key.packednormal };
                Shader *filter = wantsfilter ? loadspatialshader(layout) : nullptr;
                Shader *estimate = wantsvariance ? loadvarianceshader(layout) : nullptr;
                if(givariance && !estimate) filter = nullptr;
                if(usehistory && (!accumulate || accumulate == nullshader))
                    return unavailable(temporal ? "GI temporal shader failed" : "GI accumulation shader failed");
                if(reduced && !(checker && checkerboarddebug) && (!upsample || upsample == nullshader))
                    return unavailable("GI upsampling shader failed");
                if(display <= 1 && (!compose || compose == nullshader)) return unavailable("GI composition shader failed");
                if((countdebug || adaptivedebug) && (!count || count == nullshader)) return unavailable("GI sampling display shader failed");
                const DrawState drawstate;
                const int sourcecount = checkerboard ? 6 : temporal ? (trackmoments || momentdebug ? 5 : 3) : adaptive ? 4 : 2;
                const Textures sources(GL_TEXTURE_RECTANGLE, 0, sourcecount);
                const Textures gbuffer(gtarget, GBUFFER_UNIT, 3);
                const Textures base(gtarget, BASE_UNIT, key.basereceiver ? 1 : 0);
                const SceneBindings scene(bindless, stats || distribution);
                const GLenum historyaux = temporal || adaptive ? GL_COLOR_ATTACHMENT1 : GL_NONE;
                const GLenum traceaux = checkerboard ? GL_COLOR_ATTACHMENT1 : adaptive ? GL_COLOR_ATTACHMENT2 : GL_NONE;
                if(!raw.setup(checkerboard ? (key.width + 1)/2 : key.width, key.height, traceaux, GL_RGBA32F,
                              checkerboard ? GL_RG32F : GL_RGBA32F) ||
                   (usehistory && (!history[0].setup(key.width, key.height, historyaux) || !history[1].setup(key.width, key.height, historyaux))) ||
                   ((pathdebug || count || moments) && !diagnostic.setup(key.width, key.height)) ||
                   (checker && !checkerboarddebug && !resolved.setup(key.width, key.height)) ||
                   (((checker && checkerboarddebug) || upsample) && !upsampled.setup(vieww, viewh)) || (compose && !composed.setup(vieww, viewh)))
                    return unavailable("GI framebuffer allocation failed");
                if(!checkerboard || usehistory) traces[1].cleanup();
                if(!checker || checkerboarddebug) resolved.cleanup();
                if(!usehistory) loopi(2) history[i].cleanup();
                if(!upsample && !(checker && checkerboarddebug)) upsampled.cleanup();
                if(!compose) composed.cleanup();

                if(!reconstruct || !gispatial || spatialwidth != key.width || spatialheight != key.height || spatialguided != bool(givariance))
                {
                    if(varianceseed || spatialwidth != key.width || spatialheight != key.height)
                    {
                        variance.cleanup();
                        varianceseed = 0;
                    }
                    if(spatial.fbo[0] || spatial.failed) spatial.cleanup();
                    spatialwidth = key.width;
                    spatialheight = key.height;
                    spatialguided = givariance != 0;
                }
                if(filter && !spatial.setup(key.width, key.height, spatialguided)) filter = nullptr;
                if(estimate && !filter && display != 31) estimate = nullptr;
                if(estimate && variance.setup(key.width, key.height, GL_NONE, GL_R32F))
                {
                    const GLuint seed = filter && spatialguided ? spatial.radiance[0] : 0;
                    if(seed != varianceseed)
                    {
                        variance.bind();
                        glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_RECTANGLE, seed, 0);
                        const GLenum outputs[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
                        glDrawBuffers_(seed ? 2 : 1, outputs);
                        if(glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) estimate = nullptr;
                        varianceseed = seed;
                    }
                }
                else estimate = nullptr;
                if(!estimate)
                {
                    variance.cleanup();
                    varianceseed = 0;
                }
                if(spatialguided && !estimate) filter = nullptr;

                bool statistics = reconstruct && (filter || moments || trackmoments);
                if(checkerboard && adaptive && !raw.setstatistics(true)) return unavailable("GI adaptive packed moments allocation failed");
                Target &batchguide = checkerboard ? resolved : raw;
                if(statistics && (temporal ? (!history[0].setstatistics(true) || !history[1].setstatistics(true) ||
                                              (!checkerboard && !raw.setstatistics(true))) : !batchguide.setstatistics(true)))
                    statistics = false;
                if(!statistics)
                {
                    if(!adaptive || !checkerboard) raw.setstatistics(false);
                    if(checkerboard) resolved.setstatistics(false);
                    loopi(2) history[i].setstatistics(false);
                    filter = estimate = nullptr;
                    momentsvalid = false;
                }

                raw.bind();
                if(!checkerboard)
                    glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_RECTANGLE, pathdebug ? diagnostic.texture : 0, 0);
                const bool traceextra = pathdebug || checkerboard;
                const GLenum attachments[] = { GL_COLOR_ATTACHMENT0, traceextra ? GLenum(GL_COLOR_ATTACHMENT1) : GL_NONE, GL_COLOR_ATTACHMENT2 };
                glDrawBuffers_(adaptive || (!checkerboard && statistics) ? 3 : traceextra ? 2 : 1, attachments);
                if(!pathdebug && !count && !moments) diagnostic.cleanup();
                const bool emitters = giemissiveimportance && distribution && !ptgivalidate;
                if(emitters) importance.refresh(key.scene, key.staticgeometry, key.materialcontent, ptgistatic != 0);
                if((stats || distribution) && !importance.bind(emitters)) return unavailable("GI distribution and statistics allocation failed");
                if(stats)
                {
                    glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                    const uint zero[STATS_WORDS] = {};
                    glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, sizeof(zero), zero);
                }
                gbuffer.bind(0, inputs.color);
                gbuffer.bind(1, inputs.normal);
                gbuffer.bind(2, inputs.depth);
                if(key.basereceiver) base.bind(0, inputs.shadowoffset);

                // Fixed sampling retains the post-target raw preview. Adaptive sampling caps each pixel in the trace.
                const uint cap = ptgitargetspp ? uint(ptgitargetspp) : 16777216u;
                const bool progressive = usehistory && !temporal;
                const uint accumulatedsamples = checkerboard ? paritysamples[parity] : nominalcount;
                const uint remaining = progressive && accumulatedsamples < cap ? cap - accumulatedsamples : 0;
                const bool accept = adaptive || !progressive || remaining != 0;
                const int updatesamples = progressive && !adaptive && accept ? min(ptgisamples, int(remaining)) : ptgisamples;
                {
                    const Textures materials(GL_TEXTURE_2D, 0, bindless ? 0 : raytracing::MATERIAL_TEXTURE_UNITS);
                    const SkyBindings sky(skyactive(), SKY_UNIT, false);
                    if(emitters && importance.leaves)
                    {
                        if(!bindless) raytracing::bindreflectionmaterials();
                        importance.buildemitters(bindless);
                    }
                    const bool atmosphere = distribution && gienvimportance && !ptgivalidate &&
                                            importance.buildsky(key.atmosphere, key.skyrotation, sky, raw);
                    const Textures adaptivehistory(GL_TEXTURE_RECTANGLE, ADAPTIVE_UNIT, adaptive ? 2 : 0);
                    raw.bind();
                    trace->set();
                    const GLuint program = trace->program;
                    bindtransport(program, bindless, ptgistatic != 0, storage);
                    bindreceiver(key);
                    LOCALPARAMI(giSize, key.width, key.height);
                    if(checkerboard) LOCALPARAMI(giParity, parity);
                    LOCALPARAMI(giSettings, updatesamples, ptgibounces);
                    if(!adaptive) LOCALPARAMI(giReconstruction, statistics);
                    LOCALPARAMI(giRoulette, girussianroulette, girussianroulettestart);
                    if(adaptive)
                    {
                        adaptivehistory.bind(0, historyvalid ? history[historyindex].texture : 0);
                        adaptivehistory.bind(1, historyvalid ? history[historyindex].auxiliary : 0);
                        // Keep each resampling phase available to both checkerboard parities.
                        const uint phase = (adaptiveframe++ >> int(checkerboard)) & 31u;
                        LOCALPARAMI(giAdaptiveTrace, historyvalid, int(cap), int(phase));
                    }
                    glUniform1ui_(glGetUniformLocation_(program, "giSampleBase"), comparison ? 0u : nextsample);
                    if(!comparison) nextsample += uint(updatesamples);
                    if(comparison) LOCALPARAMI(giProfile, ptgiprofile);
                    LOCALPARAMI(giEstimator, ptgiestimator);
                    LOCALPARAMI(giEnvironmentImportance, gienvimportance);
                    LOCALPARAMI(giAtmosphereDistribution, atmosphere);
                    if(distribution)
                        glUniform2ui_(glGetUniformLocation_(program, "giEmitterLayout"),
                                      emitters && importance.leaves ? importance.uploaded : 0u, importance.leaves);
                    if(debugtrace)
                    {
                        LOCALPARAMI(giDebug, display);
                        LOCALPARAMI(giDebugBounce, ptgidebugbounce);
                        LOCALPARAMI(giDebugSource, ptgidebugsource);
                        LOCALPARAMF(giDebugWorldSize, float(worldsize));
                        LOCALPARAMI(giValidation, ptgivalidate);
                    }
                    if(stats) LOCALPARAMI(giStatsAccumulate, usehistory);
                    sky.bind(gienvimportance != 0);
                    if(progressive && accept && profiling::renderprofiler && profiling::recordingframe && !drawtex)
                    {
                        lastprofileframe = profiling::recordingframe;
                        if(!firstprofileframe) firstprofileframe = lastprofileframe;
                        ++profilesubmitted;
                    }
                    const profiling::Pass tracepass = comparison ? profiling::Pass(profiling::GI_PROFILE_FULL + ptgiprofile - 1) :
                                                     checkerboard ? profiling::GI_PACKED_TRACE :
                                                     accept ? profiling::GI_TRACE : profiling::GI_PREVIEW_TRACE;
                    draw(tracepass);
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
                    if(checkerboard) LOCALPARAMI(giParity, parity);
                    if(temporal)
                    {
                        const GLenum outputs[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
                        glDrawBuffers_(statistics ? 3 : 2, outputs);
                        sources.bind(2, historyvalid ? history[historyindex].auxiliary : 0);
                        if(statistics)
                        {
                            if(!checkerboard) sources.bind(3, raw.statistics);
                            sources.bind(4, momentsvalid ? history[historyindex].statistics : 0);
                        }
                        LOCALPARAMI(giReconstruction, statistics, historyvalid && momentsvalid, ptgitemporalframes);
                        if(checkerboard) LOCALPARAMI(giSize, key.width, key.height);
                        bindreceiver(key);
                        if(historyvalid) LOCALPARAM(giPreviousProjection, previousprojection);
                        const bool sameview = historyvalid && !memcmp(previousprojection.a.v, camprojmatrix.a.v, sizeof(matrix4));
                        LOCALPARAMI(giTemporalSettings, historyvalid, ptgitemporalframes*ptgisamples, sameview, changing);
                    }
                    else
                    {
                        LOCALPARAMI(giHistoryValid, historyvalid);
                        LOCALPARAMI(giAcceptSamples, accept);
                        if(adaptive)
                        {
                            sources.bind(2, checkerboard ? raw.statistics : raw.auxiliary);
                            sources.bind(3, historyvalid ? history[historyindex].auxiliary : 0);
                            LOCALPARAMF(giAdaptiveMinSamples, float(giadaptiveminsamples));
                            LOCALPARAMF(giAdaptiveThresholds, giadaptiveabsthreshold, giadaptivethreshold);
                        }
                    }
                    draw(temporal ? profiling::GI_TEMPORAL : (adaptive ? profiling::GI_ADAPTIVE_ACCUMULATE : profiling::GI_ACCUMULATE));
                    if(temporal) previousprojection = camprojmatrix;
                    historyindex = next;
                    historyvalid = true;
                    momentsvalid = temporal && statistics;
                    if(temporal) nominalcount = min(nominalcount + uint(ptgisamples), uint(ptgitemporalframes*ptgisamples));
                    else if(accept)
                    {
                        const uint accepted = min(remaining, uint(updatesamples));
                        if(checkerboard)
                        {
                            paritysamples[parity] += accepted;
                            nominalcount = min(paritysamples[0], paritysamples[1]);
                        }
                        else nominalcount += accepted;
                    }
                    signal = history[next].texture;
                }
                else nominalcount = uint(updatesamples);

                const GLuint sampled = signal;
                if(checker)
                {
                    if(stats && accumulate) glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                    (checkerboarddebug ? upsampled : resolved).bind();
                    if(!checkerboarddebug)
                    {
                        const GLenum outputs[] = { GL_COLOR_ATTACHMENT0, GL_NONE, GL_COLOR_ATTACHMENT2 };
                        glDrawBuffers_(!usehistory && statistics ? 3 : 1, outputs);
                    }
                    checker->set();
                    sources.bind(0, raw.texture);
                    sources.bind(1, raw.auxiliary);
                    sources.bind(2, usehistory ? sampled : 0);
                    sources.bind(3, complementary ? previousraw.texture : 0);
                    sources.bind(4, complementary ? previousraw.auxiliary : 0);
                    sources.bind(5, temporal ? history[historyindex].auxiliary : 0);
                    bindreceiver(key);
                    LOCALPARAMI(physicalLightingSize, key.width, key.height);
                    LOCALPARAMI(physicalCheckerboard, parity, complementary, 0, display);
                    LOCALPARAMI(giCheckerboardResolve, temporal ? 2 : int(usehistory), !usehistory && statistics,
                                temporal ? hadhistory : checkerboardvalid);
                    LOCALPARAMF(physicalCheckerboardFar, float(farplane));
                    LOCALPARAM(giCurrentWorld, linearworldmatrix);
                    if(temporal) LOCALPARAM(giCurrentView, cammatrix);
                    if(complementary)
                    {
                        LOCALPARAM(giPreviousWorld, checkerboardworld);
                        LOCALPARAM(physicalPreviousProjection, checkerboardprojection);
                        LOCALPARAMI(physicalCheckerboardStationary,
                                    !memcmp(checkerboardprojection.a.v, camprojmatrix.a.v, sizeof(matrix4)));
                    }
                    draw(profiling::GI_CHECKERBOARD_RECONSTRUCT);
                    signal = checkerboarddebug ? upsampled.texture : resolved.texture;
                }
                const GLuint guide = temporal ? history[historyindex].statistics : batchguide.statistics;
                if(filter || estimate)
                {
                    const int iterations = display >= 35 && display <= 40 ? display - 34 : gispatialiterations;
                    signal = denoise(signal, guide, key, inputs, gtarget, estimate, filter, iterations, spatialguided);
                }
                if(display == 2) signal = raw.texture;
                else if(pathdebug) signal = diagnostic.texture;
                else if(count)
                {
                    diagnostic.bind();
                    sources.bind(0, checkerboard && usehistory ? sampled : signal);
                    count->set();
                    if(adaptivedebug)
                    {
                        sources.bind(1, adaptive ? history[historyindex].auxiliary : 0);
                        LOCALPARAMI(giDebug, display);
                        LOCALPARAMI(giAdaptiveAvailable, adaptive);
                    }
                    screenquad();
                    signal = diagnostic.texture;
                }
                else if(moments)
                {
                    diagnostic.bind();
                    sources.bind(0, guide);
                    sources.bind(1, estimate ? variance.texture : 0);
                    moments->set();
                    LOCALPARAMI(giMomentDebug, display, statistics && (display != 31 || estimate));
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
                    const Textures materials(GL_TEXTURE_2D, 0, bindless ? 0 : raytracing::MATERIAL_TEXTURE_UNITS);
                    const Textures incident(GL_TEXTURE_RECTANGLE, INCIDENT_UNIT, 1);
                    const SkyBindings sky(skyactive(), SKY_UNIT, false);
                    composed.bind();
                    incident.bind(0, signal);
                    compose->set();
                    const GLuint program = compose->program;
                    bindtransport(program, bindless, ptgistatic != 0, storage);
                    bindreceiver(key);
                    LOCALPARAMI(giFallbackDepth, ptgivalidate ? 0 : ptgibounces);
                    LOCALPARAMI(giRoulette, girussianroulette, girussianroulettestart);
                    LOCALPARAMI(giEstimator, ptgiestimator);
                    LOCALPARAMI(giEnvironmentImportance, gienvimportance);
                    LOCALPARAMI(giAtmosphereDistribution, 0);
                    glUniform1ui_(glGetUniformLocation_(program, "giFallbackSample"), nextsample);
                    LOCALPARAMF(giIntensity, ptgiintensity);
                    sky.bind(gienvimportance != 0);
                    draw(profiling::GI_COMPOSE);
                    signal = composed.texture;
                }

                setstatus(temporal ? (bindless ? "active (bindless, temporal)" : "active (single material batch, temporal)") :
                                     (bindless ? "active (bindless)" : "active (single material batch)"));
                statssubmitted = stats;
                checkerboardvalid = checkerboard && !usehistory;
                if(checkerboardvalid)
                {
                    checkerboardworld = linearworldmatrix;
                    checkerboardprojection = camprojmatrix;
                }
                if(checkerboard) ++checkerboardframe;
                lasttrace = traceindex;
                lastparity = parity;
                previous = key;
                resultvalid = true;
                diagnosticvalid = pathdebug || count || moments;
                adaptivevalid = adaptive;
                return { signal, display };
            }

            ICOMMAND(ptgireport, "", (),
            {
                const Target &raw = traces[lasttrace];
                const uint64_t bytes = traces[0].bytes() + traces[1].bytes() + resolved.bytes() +
                                       history[0].bytes() + history[1].bytes() + diagnostic.bytes() + upsampled.bytes() +
                                       composed.bytes() + variance.bytes() + importance.capacity + importance.skybuild.bytes() +
                                       (spatial.fbo[0] ? uint64_t(spatialwidth)*spatialheight*(spatialguided ? 40 : 32) : 0);
                const char *reportstatus = !ptgi ? "disabled" : !raytracedlighting ? "requires raytracedlighting 1" :
                                           !physical() ? "waiting for Physical lighting in the main view" : status;
                conoutf("PTGI %s, logical %d x %d, trace %d x %d, depth limit %d, nominal spp %u, %" PRIu64 " bytes",
                        reportstatus, resultvalid ? previous.width : 0, resultvalid ? previous.height : 0,
                        raw.width, raw.height, ptgibounces, nominalcount, bytes);
                if(resultvalid && previous.checkerboard) conoutf("PTGI checkerboard parity %d", lastparity);
                conoutf("PTGI last reset #%u: %s", resetcount, lastreset);
                if(adaptivevalid)
                    conoutf("PTGI adaptive sampling active, %" PRIu64 " bytes for progressive moments",
                            16*(2*uint64_t(previous.width)*previous.height + uint64_t(raw.width)*raw.height));
                if(profilesubmitted)
                    conoutf("PTGI progressive GPU time: trace %.3f ms (%u/%u resolved), accumulation %.3f ms (%u/%u resolved)",
                            traceprofilemillis, traceprofilecompleted, profilesubmitted,
                            accumulateprofilemillis, accumulateprofilecompleted, profilesubmitted);
                conoutf("PTGI emissive candidates %u surfaces, %u triangles, %u in active table. GI distribution buffers %" PRIu64 " bytes.",
                        importance.surfaces, uint(importance.candidates.size()),
                        giemissiveimportance && importance.leaves ? importance.uploaded : 0u,
                        uint64_t(importance.capacity + importance.skybuild.bytes()));
                if(ptgitemporal && !ptgistatic && !ptgivalidate) conoutf("PTGI temporal history limit %d frames", ptgitemporalframes);
                if(!statssubmitted)
                {
                    if(ptgistats) conoutf("PTGI counters are waiting for an instrumented trace or are unavailable on this GPU.");
                    return;
                }
                // Explicit console readback only. Normal rendering never waits for these counters.
                GLint previousbuffer;
                glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previousbuffer);
                glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                glBindBuffer_(GL_COPY_READ_BUFFER, importance.buffer);
                uint counters[STATS_WORDS];
                glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, sizeof(counters), counters);
                glBindBuffer_(GL_COPY_READ_BUFFER, previousbuffer);
                uint64_t work[5];
                loopi(5) work[i] = (uint64_t(counters[i + 5]) << 32) | counters[i];
                const uint64_t accumulated = (uint64_t(counters[12]) << 32) | counters[11];
                const uint64_t eligible = previous.checkerboard ? counters[32] : work[0];
                conoutf("PTGI eligible %" PRIu64 ", paths %" PRIu64 ", ClosestHit %" PRIu64 ", AnyHit %" PRIu64
                        ", mean path length %.2f (max %u), mean eligible spp %.2f",
                        eligible, work[1], work[2], work[3], double(work[4])/max(uint64_t(1), work[1]), counters[10],
                        double(accumulated)/max(uint64_t(1), historyvalid ? eligible : uint64_t(counters[30])));
                const uint64_t roulette = (uint64_t(counters[28]) << 32) | counters[26];
                const uint64_t depth = (uint64_t(counters[29]) << 32) | counters[27];
                conoutf("PTGI roulette terminations %" PRIu64 ", depth-limit terminations %" PRIu64
                        ", active sampling pixels %u, converged pixels %u",
                        roulette, depth, counters[30], counters[31]);
                uint64_t sampling[6];
                loopi(6) sampling[i] = (uint64_t(counters[20 + i]) << 32) | counters[14 + i];
                loopi(2)
                {
                    const uint64_t samples = sampling[3*i];
                    const uint64_t visible = sampling[3*i + 1];
                    const uint64_t queries = sampling[3*i + 2];
                    conoutf("PTGI %s samples %" PRIu64 ", visible %" PRIu64 ", occluded %" PRIu64 ", AnyHit %" PRIu64,
                            i == 0 ? "environment" : "emissive", samples, visible, queries - visible, queries);
                }
                if(ptgitemporal && !ptgistatic && !ptgivalidate)
                    conoutf("PTGI temporal history reused at %u receivers", counters[13]);
                if(previous.checkerboard)
                    conoutf("PTGI checkerboard complementary %u, spatial %u, history rejected %u", counters[33], counters[34], counters[35]);
            });

            ICOMMAND(ptgipixel, "ii", (int *x, int *y), inspectpixel(*x, *y));
        }
    }
}
