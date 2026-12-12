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

#include <set>

namespace renderer
{
    namespace lighting
    {
        namespace gi
        {
            namespace
            {
                constexpr int SKY_UNIT = 19;
                constexpr int ADAPTIVE_UNIT = 23;
                constexpr int STATS_BINDING = 13, STATS_WORDS = 36, SKY_ROWS = 32, SKY_COLUMNS = 64;
                constexpr size_t DISTRIBUTION_HEADER = sizeof(uint)*(STATS_WORDS + SKY_ROWS*(SKY_COLUMNS + 1));
                constexpr const char *shaderfile = "sauerract/config/glsl/raytracing/gi/render.cfg";

                bool shaderaliases, bakealiases;

                struct Target
                {
                    GLuint texture = 0, auxiliary = 0, fbo = 0;
                    GLenum auxiliaryattachment = GL_NONE, auxiliaryformat = GL_RGBA32F;
                    GLenum format = GL_RGBA32F;
                    int width = 0, height = 0;

                    void cleanup()
                    {
                        if(fbo) glDeleteFramebuffers_(1, &fbo);
                        if(texture) glDeleteTextures(1, &texture);
                        if(auxiliary) glDeleteTextures(1, &auxiliary);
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

                    void bind() const
                    {
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
                        glViewport(0, 0, width, height);
                    }

                    uint64_t bytes() const
                    {
                        const int extrabytes = auxiliary ? (auxiliaryformat == GL_RG32F ? 8 : 16) : 0;
                        return uint64_t(width)*height*((format == GL_R32F ? 4 : 16) + extrabytes);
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
                    return units > ADAPTIVE_UNIT + 1 && hwtexunits >= (bindless ? 7 : 23) && blocks >= 6 &&
                           bindings > raytracing::MATERIAL_BINDING;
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
                                 profiling::Pass pass)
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

                    void buildemitters(bool bindless, profiling::Pass pass)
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
                                  profiling::Pass pass, bool bake = false)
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
                } bakeimportance;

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
            }

            VARP(ptgibounces, 1, 4, 16);
            VARP(gispatialiterations, 1, 5, 6); // Also controls baked GI atlas filtering.
            VARP(gienvimportance, 0, 1, 1);
            VARP(giemissiveimportance, 0, 1, 1);
            VARP(girussianroulette, 0, 1, 1);
            VARP(girussianroulettestart, 1, 3, 16);
            VAR(ptgiestimator, 0, 0, 2);
            // Compatibility with saved configurations. Diffuse tracing is bake/debug only.
            VAR(ptgi, 0, 0, 1);

            bool environmentimportance()
            {
                return (baking::gibakeenvironmentimportance &&
                        (baking::lightmapbakerunning(baking::INDIRECT_BAKE) || baking::lightmapbakeautomatic(baking::INDIRECT_BAKE))) ||
                       (gienvimportance && (baking::lightmapbakerunning(baking::SKY_BAKE) ||
                                           baking::lightmapbakeautomatic(baking::SKY_BAKE) ||
                                           (baking::giworlddebug && baking::worldreceiver.selected && (baking::giworldsignals & 1))));
            }

            void requestworlddebug(bool physical)
            {
                raytracing::require(raytracing::GI_WORLD_DEBUG, physical && baking::giworlddebug && baking::worldreceiver.selected);
            }

            void deactivate()
            {
                requestworlddebug(false);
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
                requestworlddebug(raytracedlighting != 0);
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
                    lightmapbakewaiting(signal, "exceeds the GPU's shader storage or texture binding limits", true);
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
                    lightmapbakewaiting(signal, "requires bindless texture access for this material set", true);
                    return;
                }

                const bool environment = indirect ? gibakeenvironmentimportance : gienvimportance;
                const bool emitters = indirect && gibakeemissiveimportance;
                const bool atmosphere = usesky && key.atmosphere && environment;
                const bool distribution = (atmosphere || emitters) && bindings > STATS_BINDING && blocks >= baseblocks + 1 + int(bindless);
                if(!loadbakealiases())
                {
                    lightmapbakewaiting(signal, "could not load its shader definitions", true);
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
                    lightmapbakewaiting(signal, pending ? "is preparing the trace shader" : "could not compile the trace shader", !pending);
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
                        lightmapbakewaiting(signal, "could not allocate proposal storage", true);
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

            const char *renderprobebaketrace(bool assisted, const LightStorage &storage, bool &pending)
            {
                pending = false;
                if(!raytracing::prepare() || raytracing::scenepending() || !raytracing::preparereflectionmaterials())
                {
                    pending = true;
                    return "waiting for the static scene and materials";
                }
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
                const float rotation = physicalskysourceactive() ? getskyboxrotation() : 0;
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
                const SkyBindings sky(physicalskysourceactive(), SKY_UNIT, false);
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

        }
    }
}
