#include "../../engine/engine.h"
#include "internal.h"
#include "../lighting/lighting.h"
#include "../profiler.h"

#include <algorithm>
#include <chrono>
#include <cstddef>

namespace renderer
{
    namespace raytracing
    {
        static_assert(sizeof(GPUTriangle) == 48 && offsetof(GPUTriangle, surface) == 12 && offsetof(GPUTriangle, surfacedata) == 28 &&
                          offsetof(GPUTriangle, owner) == 44, "Ray tracing triangle layout must match std430");

        static Storage world;
        static int consumers;
        constexpr int hierarchyconsumers = SURFACE_QUERIES | SURFACE_DEBUG | REFLECTIONS | LIGHT_VISIBILITY | GI_WORLD_DEBUG | SKY_BAKE | PROBE_BAKE;
        static uint revision, staticrevision, requested = 1, submitted;
        static uint geometryrevision, surfacerevision, modelrevision, mapmodelrevision;
        static int editmillis, retrymillis;
        static bool uploadfailed, refreshonresume;
        static std::unique_ptr<Update> published, pending;
        static TopLevel toplevel;
        static std::vector<Instance> residentinstances;
        static SDL_Thread *updateworker;
        static GLint64EXT blocklimit;
        static bool checkedlimits, worldvalid;
        static SurfaceData readsurface;
        static Scene *job;
        static SDL_Thread *worker;
        static std::vector<Ray> comparisonrays;
        static bool comparisonvalidate, comparisonmaterials;
        static int comparisonedgelayout = -1;

        static void invalidate();
        VARFP(rtbvhlayout, BINARY, CWBVH, CWBVH, invalidate());

        bool supported()
        {
            if(glcomputeversion < 430 || !hasSSBO || !glBindBufferBase_ || !glGetInteger64v_ ||
               !glGenBuffers_ || !glDeleteBuffers_ || !glBindBuffer_ || !glBufferData_ || !glUniform1ui_ || !glGetUniformLocation_ ||
               !arenasupported()) return false;
            if(!checkedlimits)
            {
                GLint bindings = 0, blocks = 0;
                glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
                if(bindings >= BINDING_COUNT && blocks >= BUFFER_COUNT) glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &blocklimit);
                checkedlimits = true;
            }
            return blocklimit > 0;
        }

        void release(Storage &storage)
        {
            if(storage.buffers[0] || storage.buffers[1]) glDeleteBuffers_(BUFFER_COUNT, storage.buffers);
            storage = {};
        }

        void appendgputriangles(std::vector<GPUTriangle> &target, const std::vector<Triangle> &source, bool legacy)
        {
            // The diagnostic upload places the original vertices in the same std430 lanes as the edges.
            for(const Triangle &t : source)
            {
                const vec ab = legacy ? t.b : vec(t.b).sub(t.a), ac = legacy ? t.c : vec(t.c).sub(t.a);
                target.push_back({ t.a, t.surface, ab, t.surfacedata, ac, t.owner });
            }
        }

        bool upload(const Scene &scene, int layout, Storage &target, double &elapsed, const GLuint *timestamps, bool legacy)
        {
            const auto start = std::chrono::steady_clock::now();
            std::vector<uint> words;
            const auto appendlayout = [&](const LayoutData &data)
            {
                const size_t base = words.size();
                words.insert(words.end(), data.words.begin(), data.words.end());
                packintersectionflags(data, words.data() + base + data.words[2]);
            };
            appendlayout(scene.layouts[layout]);
            size_t trianglecount = scene.triangles.size();
            for(const auto &model : scene.benchmarkmeshes) trianglecount += model->geometry.triangles.size();
            std::vector<GPUTriangle> triangles;
            triangles.reserve(trianglecount);
            appendgputriangles(triangles, scene.triangles, legacy);
            std::map<const MeshData *, std::array<uint, 2>> addresses;
            for(const auto &model : scene.benchmarkmeshes)
            {
                const Scene &geometry = model->geometry;
                addresses.emplace(model.get(), std::array<uint, 2>{ uint(words.size()), uint(triangles.size()) });
                appendlayout(geometry.layouts[layout]);
                appendgputriangles(triangles, geometry.triangles, legacy);
            }
            std::vector<uint> records(SCENE_HEADER_WORDS, 0);
            const auto &root = scene.benchmarkroot.words;
            records[0] = root.empty() ? ~0u : uint(words.size());
            words.insert(words.end(), root.begin(), root.end());
            records[4] = scene.comparematerials ? scene.layouts[layout].words[3] : 0;
            records[5] = uint(words.size());
            records[6] = WORLD;
            words.insert(words.end(), { 0u, 1u, WORLD, 0u, 0u });
            for(const Instance &instance : scene.benchmarkinstances)
            {
                const auto &address = addresses.at(instance.mesh);
                records[1] |= instance.mask;
                const uint shading = scene.comparematerials ? address[0] + instance.mesh->geometry.layouts[layout].words[3] : 0u;
                appendinstance(records, instance, address[0], address[1], shading);
            }
            const uint scenebase = uint(words.size());
            words.insert(words.end(), records.begin(), records.end());
            const size_t nodebytes = words.size()*sizeof(uint), trianglebytes = triangles.size()*sizeof(GPUTriangle);
            if(!nodebytes || !trianglebytes || nodebytes > size_t(blocklimit) || trianglebytes > size_t(blocklimit))
            {
                conoutf(CON_WARN, "Ray tracing scene exceeds the shader storage block limit or is empty");
                return false;
            }

            GLint previous = 0;
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
            {
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
            Storage replacement;
            glGenBuffers_(BUFFER_COUNT, replacement.buffers);
            glQueryCounter_(timestamps[0], GL_TIMESTAMP);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement.buffers[0]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(nodebytes), words.data(), GL_STATIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement.buffers[1]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(trianglebytes), triangles.data(), GL_STATIC_DRAW);
            glQueryCounter_(timestamps[1], GL_TIMESTAMP);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
            if(glGetError() != GL_NO_ERROR)
            {
                release(replacement);
                conoutf(CON_WARN, "Could not upload ray tracing world geometry");
                return false;
            }
            replacement.scenebase = scenebase;
            replacement.bytes = nodebytes + trianglebytes;
            replacement.packedbytes = replacement.bytes;
            replacement.trianglebytes = trianglebytes;
            release(target);
            target = replacement;
            elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            return true;
        }

        void require(Consumer consumer, bool enabled)
        {
            if(enabled) consumers |= consumer;
            else if(consumers & consumer)
            {
                consumers &= ~consumer;
                if(!consumers) refreshonresume = world.bytes != 0;
            }
        }

        static void invalidate()
        {
            ++requested;
            editmillis = totalmillis;
            if(pending) pending->cancelled.store(true, std::memory_order_relaxed);
            if(job) job->cancelled.store(true, std::memory_order_relaxed);
            std::vector<Ray>().swap(comparisonrays);
            cancelbenchmark();
        }

        void setsurfacedata(SurfaceData read)
        {
            if(readsurface == read) return;
            readsurface = read;
            ++surfacerevision;
            invalidate();
        }

        void instanceschanged()
        {
            ++mapmodelrevision;
            invalidate();
        }

        void modelschanged()
        {
            ++modelrevision;
            invalidate();
        }

        bool trackingmodels()
        {
            return worldvalid && (consumers & hierarchyconsumers);
        }

        void worldready(bool authoredchanged)
        {
            if(authoredchanged || !worldvalid)
            {
                ++geometryrevision;
                invalidate();
            }
            worldvalid = true;
        }

        void mapchanged()
        {
            worldvalid = false;
            invalidate();
            release(world);
            releasearena();
            resetupdateprofile();
            clearinstances();
            published.reset();
            residentinstances.clear();
            toplevel = {};
            retrymillis = 0;
            uploadfailed = false;
            refreshonresume = false;
            releasematerials();
            cleanupdebug();
            resetreflections();
        }

        bool benchmarkbusy()
        {
            return !comparisonrays.empty() || (job && job->comparison && !job->cancelled.load(std::memory_order_relaxed));
        }

        bool requestbenchmark(std::vector<Ray> &rays, bool validate, bool materials, int edgecomparisonlayout)
        {
            if(!worldvalid || benchmarkbusy() || !supported()) return false;
            comparisonrays.swap(rays);
            comparisonvalidate = validate;
            comparisonmaterials = materials;
            comparisonedgelayout = edgecomparisonlayout;
            return true;
        }

        static int SDLCALL buildscene(void *data)
        {
            Scene &scene = *static_cast<Scene *>(data);
            extractworld(scene);
            if(!scene.cancelled.load(std::memory_order_relaxed) && !scene.triangles.empty())
            {
                buildbvh(scene);
                if(!scene.cancelled.load(std::memory_order_relaxed)) buildcomparison(scene);
            }
            scene.done.store(true, std::memory_order_release);
            return 0;
        }

        static int SDLCALL buildpartial(void *data)
        {
            Update &update = *static_cast<Update *>(data);
            for(const auto &mesh : update.dirty)
            {
                if(update.cancelled.load(std::memory_order_relaxed)) break;
                auto previous = update.previous.find(mesh.get());
                const MeshData *prior = previous == update.previous.end() ? nullptr : previous->second.get();
                if(mesh == update.staticworld) buildstatic(update, prior);
                else buildmesh(*mesh, prior, update);
            }
            update.done.store(true, std::memory_order_release);
            return 0;
        }

        static bool sameinstance(const Instance &a, const Instance &b)
        {
            return a.mesh == b.mesh && a.id == b.id && a.mask == b.mask && !memcmp(a.forward, b.forward, sizeof(a.forward));
        }

        void visitresidentinstances(ResidentInstanceVisitor visit, void *context)
        {
            for(size_t i = 0; i < residentinstances.size(); ++i)
            {
                const Instance &instance = residentinstances[i];
                visit(instance.id, instance.mask, instance.mesh->visibilitysignature, toplevel.bounds[i].data(), instance.forward, context);
            }
        }

        unsigned int staticgeneration()
        {
            return staticrevision;
        }

        const Update *publishedgeometry()
        {
            return ready() && !uploadfailed ? published.get() : nullptr;
        }

        bool sceneuploadfailed()
        {
            return uploadfailed;
        }

        void visitstaticcasters(StaticCasterVisitor visit, void *context)
        {
            if(!published || !published->staticworld) return;
            const auto emit = [&](const Chunk &part, uint mask)
            {
                if(part.count) visit(part.id, mask, part.revision, part.lo, part.hi, context);
            };
            for(const auto &entry : published->chunks) emit(entry.second, WORLD);
            for(const auto &entry : published->staticmodels) emit(entry.second, STATIC_MODEL);
        }

        static bool publish(Update &scene, bool built)
        {
            snapshotinstances(scene, false);
            if(built && scene.generation != requested) return false;
            const bool staticchanged = built && published->staticworld != scene.staticworld;
            const bool cachechanged = staticchanged || (built && (published->models != scene.models || published->poses != scene.poses));
            if(!cachechanged && !uploadfailed && residentinstances.size() == scene.instances.size() &&
               std::equal(residentinstances.begin(), residentinstances.end(), scene.instances.begin(), sameinstance))
            {
                if(built) profileupdates(scene, &scene, false, false, 0, 0, 0);
                return true;
            }

            using Clock = std::chrono::steady_clock;
            auto start = Clock::now();
            TopLevel next = toplevel;
            bool refit = false, newroot = updatetlas(next, scene.instances, refit);
            double tlasms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            start = Clock::now();
            // Snapshot material acceptance on the render thread before encoding the GPU leaf words.
            const bool stagematerials = built &&
                                        (consumers & hierarchyconsumers);
            const size_t previousflags = stagematerials ? stageintersectionflags(scene.materials) : 0;
            size_t uploaded = 0;
            bool success;
            {
                profiling::Scope uploadprofile(profiling::RT_UPLOAD);
                success = publishscene(scene, next, world, size_t(blocklimit), uploaded, newroot);
            }
            if(!success)
            {
                if(stagematerials) discardstagedintersectionflags(previousflags);
                if(!uploadfailed) conoutf(CON_WARN, "Could not publish ray tracing scene. Retrying GPU allocation.");
                uploadfailed = true;
                retrymillis = totalmillis + 250;
                return false;
            }
            uploadfailed = false;
            retrymillis = 0;
            toplevel = std::move(next);
            residentinstances = scene.instances;
            if(built) setsurfacematerials(scene.materials);
            if(staticchanged)
            {
                ++staticrevision;
                invalidatereflectionhistory();
                lighting::invalidatelegacyhistory();
            }
            if(!++revision) ++revision;
            double uploadms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            profileupdates(scene, built ? &scene : NULL, newroot, refit, tlasms, uploaded, uploadms);
            return true;
        }

        static void service(bool loading = false)
        {
            if(job && job->done.load(std::memory_order_acquire))
            {
                SDL_WaitThread(worker, NULL);
                worker = NULL;
                if(job->generation == requested && !job->cancelled.load(std::memory_order_relaxed)) benchmarkready(*job);
                delete job;
                job = NULL;
            }

            if(pending && pending->done.load(std::memory_order_acquire))
            {
                if(updateworker) SDL_WaitThread(updateworker, NULL);
                updateworker = NULL;
                if(pending->cancelled.load(std::memory_order_relaxed) || pending->generation != requested)
                {
                    pending.reset();
                    profilepending(0);
                }
                else if(consumers && !mainmenu && totalmillis >= retrymillis && publish(*pending, true))
                {
                    submitted = pending->generation;
                    refreshonresume = false;
                    pending->previous.clear();
                    pending->dirty.clear();
                    published = std::move(pending);
                }
            }

            if((!consumers && comparisonrays.empty()) || !worldvalid || mainmenu || !supported()) return;
            if(consumers && published && (!uploadfailed || (!pending && totalmillis >= retrymillis)) &&
               published->mapmodelrevision == mapmodelrevision && published->modelrevision == modelrevision)
            {
                if(publish(*published, false) && submitted == requested) refreshonresume = false;
            }
            if(job || pending) return;
            if(!comparisonrays.empty())
            {
                job = new Scene;
                job->generation = requested;
                job->layout = rtbvhlayout;
                job->comparison = true;
                job->validate = comparisonvalidate;
                job->comparematerials = comparisonmaterials;
                job->edgecomparisonlayout = comparisonedgelayout;
                job->rays.swap(comparisonrays);
                if(comparisonmaterials)
                {
                    if(!published || !ready() || published->generation != requested)
                    {
                        conoutf(CON_WARN, "Ray tracing material validation requires a current published scene");
                        delete job;
                        job = NULL;
                        return;
                    }
                    job->materials = published->materials;
                }
                snapshotworld(*job, readsurface);
                if(comparisonmaterials && job->materials.size() != published->materials.size())
                {
                    conoutf(CON_WARN, "Ray tracing material validation could not match the snapshot material table");
                    delete job;
                    job = NULL;
                    return;
                }
                worker = SDL_CreateThread(buildscene, "RT comparison", job);
                if(!worker)
                {
                    conoutf(CON_WARN, "Could not start ray tracing comparison worker");
                    delete job;
                    job = NULL;
                }
                return;
            }

            if(!consumers || (submitted == requested && published && !instancesneedbuild(*published)) ||
               (published && submitted != requested && !loading && totalmillis - editmillis < 35) || totalmillis < retrymillis) return;

            auto start = std::chrono::steady_clock::now();
            if(!published) published = std::make_unique<Update>();
            pending = std::make_unique<Update>();
            pending->generation = requested;
            pending->layout = rtbvhlayout;
            pending->geometryrevision = geometryrevision;
            pending->surfacerevision = surfacerevision;
            pending->modelrevision = modelrevision;
            pending->mapmodelrevision = mapmodelrevision;
            const bool sameformat = published->staticworld && published->layout == pending->layout;
            pending->reuseworld = sameformat && published->surfacerevision == surfacerevision;
            pending->reusemodels = sameformat && published->modelrevision == modelrevision;
            snapshotupdate(*pending, *published, readsurface);
            snapshotinstances(*pending, true);
            profilepending(uint(pending->dirty.size()));
            pending->extractionms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if(pending->dirty.empty()) pending->done.store(true, std::memory_order_release);
            else
            {
                updateworker = SDL_CreateThread(buildpartial, "RT BLAS update", pending.get());
                if(!updateworker)
                {
                    conoutf(CON_WARN, "Could not start ray tracing update worker");
                    retrymillis = totalmillis + 250;
                    pending.reset();
                    profilepending(0);
                }
            }
        }

        void update()
        {
            service();
            pollbenchmark();
        }

        void waitforscene()
        {
            if(!consumers || mainmenu || !scenepending()) return;
            Uint32 lastpump = SDL_GetTicks();
            while(scenepending())
            {
                service(true);
                // Allocation or worker creation can fail. The normal renderer can retry them later.
                if((!job && !pending) || !scenepending()) break;
                if(SDL_GetTicks() - lastpump >= 100)
                {
                    clientkeepalive();
                    SDL_PumpEvents();
                    lastpump = SDL_GetTicks();
                }
                SDL_Delay(1);
            }
        }

        bool prepare()
        {
            return consumers && !refreshonresume && ready();
        }

        bool refreshintersectionflags()
        {
            if(!world.bytes) return true;
            profiling::Scope uploadprofile(profiling::RT_UPLOAD);
            return uploadintersectionflags(world);
        }

        void cleanup()
        {
            mapchanged();
            cleanupreflections();
            cleanupcandelabluenoise();
            if(worker)
            {
                SDL_WaitThread(worker, NULL);
                delete job;
                job = NULL;
                worker = NULL;
            }
            if(updateworker) SDL_WaitThread(updateworker, NULL);
            updateworker = NULL;
            pending.reset();
            consumers = 0;
            checkedlimits = false;
            blocklimit = 0;
            readsurface = NULL;
        }

        bool ready()
        {
            return world.bytes != 0;
        }

        bool scenepending()
        {
            return worldvalid && !uploadfailed && (refreshonresume || submitted != requested) && supported();
        }

        bool reflectionwideblases()
        {
            return published && published->layout == CWBVH;
        }

        bool instancetraversalactive()
        {
            return !residentinstances.empty();
        }

        unsigned int generation()
        {
            return revision;
        }

        unsigned long long bytes()
        {
            return world.bytes;
        }

        unsigned int traversalstackwords()
        {
            return world.stackwords;
        }

        size_t packedgeometrybytes()
        {
            return world.packedbytes;
        }

        size_t staticgeometrybytes()
        {
            return world.staticbytes;
        }

        size_t trianglebufferbytes()
        {
            return world.trianglebytes;
        }

        void bindscene(int scenelocation)
        {
            ASSERT(ready());
            if(scenelocation < 0)
            {
                GLint program = 0;
                glGetIntegerv(GL_CURRENT_PROGRAM, &program);
                if(program) scenelocation = glGetUniformLocation_(GLuint(program), "rtSceneBase");
            }
            bind(world, scenelocation);
        }

        void scenebounds(vec &lo, vec &hi)
        {
            lo = world.lo;
            hi = world.hi;
        }
    }
}
