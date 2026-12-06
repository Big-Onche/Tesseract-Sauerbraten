#include "../../engine/engine.h"
#include "internal.h"
#include "../profiler.h"

#include <algorithm>
#include <chrono>
#include <cstddef>

namespace renderer
{
    namespace raytracing
    {
        static_assert(sizeof(Triangle) == 48 && offsetof(Triangle, surface) == 12 && offsetof(Triangle, surfacedata) == 28 &&
                          offsetof(Triangle, primitive) == 44, "Ray tracing triangle layout must match std430");

        static Storage world;
        static int consumers;
        static uint revision, requested = 1, submitted;
        static uint geometryrevision, surfacerevision, modelrevision;
        static int editmillis, retrymillis;
        static bool uploadfailed;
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
        static bool comparisonvalidate;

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

        bool upload(const Scene &scene, int layout, Storage &target, double *elapsed)
        {
            std::vector<uint> words = scene.layouts[layout].words;
            std::vector<Triangle> triangles = scene.triangles;
            std::map<const MeshData *, std::array<uint, 2>> addresses;
            addresses.emplace(nullptr, std::array<uint, 2>{ 0, 0 });
            for(const auto &model : scene.benchmarkmeshes)
            {
                const Scene &geometry = model->geometry;
                const auto &meshwords = geometry.layouts[layout].words;
                addresses.emplace(model.get(), std::array<uint, 2>{ uint(words.size()), uint(triangles.size()) });
                words.insert(words.end(), meshwords.begin(), meshwords.end());
                triangles.insert(triangles.end(), geometry.triangles.begin(), geometry.triangles.end());
            }
            std::vector<uint> records(1, uint(words.size()));
            const auto &root = scene.benchmarkroot.words;
            words.insert(words.end(), root.begin(), root.end());
            for(const Instance &instance : scene.benchmarkinstances)
            {
                const auto &address = addresses.at(instance.mesh);
                appendinstance(records, instance, address[0], address[1], 0);
            }
            const uint scenebase = uint(words.size());
            words.insert(words.end(), records.begin(), records.end());
            const size_t nodebytes = words.size()*sizeof(uint), trianglebytes = triangles.size()*sizeof(Triangle);
            if(!nodebytes || !trianglebytes || nodebytes > size_t(blocklimit) || trianglebytes > size_t(blocklimit))
            {
                conoutf(CON_WARN, "Ray tracing scene exceeds the shader storage block limit or is empty");
                return false;
            }

            const auto start = elapsed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
            GLint previous = 0;
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
            {
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
            Storage replacement;
            glGenBuffers_(BUFFER_COUNT, replacement.buffers);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement.buffers[0]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(nodebytes), words.data(), GL_STATIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement.buffers[1]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(trianglebytes), triangles.data(), GL_STATIC_DRAW);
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
            release(target);
            target = replacement;
            if(elapsed) *elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            return true;
        }

        void require(Consumer consumer, bool enabled)
        {
            if(enabled) consumers |= consumer;
            else consumers &= ~consumer;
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
            invalidate();
        }

        void modelschanged()
        {
            ++modelrevision;
            invalidate();
        }

        bool trackingmodels()
        {
            return worldvalid && (consumers & (SURFACE_QUERIES | SURFACE_DEBUG | REFLECTIONS));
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
            releasematerials();
            releasedebug();
            cleanupreflections();
        }

        bool benchmarkbusy()
        {
            return !comparisonrays.empty() || (job && job->comparison && !job->cancelled.load(std::memory_order_relaxed));
        }

        bool requestbenchmark(std::vector<Ray> &rays, bool validate)
        {
            if(!worldvalid || benchmarkbusy() || !supported()) return false;
            comparisonrays.swap(rays);
            comparisonvalidate = validate;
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
                buildmesh(*mesh, previous == update.previous.end() ? NULL : previous->second.get(), update);
            }
            update.done.store(true, std::memory_order_release);
            return 0;
        }

        static bool sameinstance(const Instance &a, const Instance &b)
        {
            return a.mesh == b.mesh && a.id == b.id && a.mask == b.mask && !memcmp(a.forward, b.forward, sizeof(a.forward));
        }

        static bool publish(Update &scene, bool built)
        {
            snapshotinstances(scene, false);
            if(built && scene.generation != requested) return false;
            const bool cachechanged = built && (published->models != scene.models || published->poses != scene.poses);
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
            size_t uploaded = 0;
            bool success;
            {
                profiling::Scope uploadprofile(profiling::RT_UPLOAD);
                success = publishscene(scene, next, world, size_t(blocklimit), uploaded, newroot);
            }
            if(!success)
            {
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
            if(!++revision) ++revision;
            double uploadms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            profileupdates(scene, built ? &scene : NULL, newroot, refit, tlasms, uploaded, uploadms);
            return true;
        }

        static void service()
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
                else if(totalmillis >= retrymillis && publish(*pending, true))
                {
                    submitted = pending->generation;
                    pending->previous.clear();
                    pending->dirty.clear();
                    published = std::move(pending);
                }
            }

            if(!worldvalid || mainmenu || !supported()) return;
            if(published && (consumers || world.bytes) && (!uploadfailed || (!pending && totalmillis >= retrymillis))) publish(*published, false);
            if(job || pending) return;
            if(!comparisonrays.empty())
            {
                job = new Scene;
                job->generation = requested;
                job->layout = rtbvhlayout;
                job->comparison = true;
                job->validate = comparisonvalidate;
                job->rays.swap(comparisonrays);
                snapshotworld(*job, readsurface);
                worker = SDL_CreateThread(buildscene, "RT comparison", job);
                if(!worker)
                {
                    conoutf(CON_WARN, "Could not start ray tracing comparison worker");
                    delete job;
                    job = NULL;
                }
                return;
            }

            if((!consumers && !published) || (submitted == requested && published && !instancesneedbuild(*published)) ||
               (published && submitted != requested && totalmillis - editmillis < 35) || totalmillis < retrymillis) return;

            auto start = std::chrono::steady_clock::now();
            if(!published) published = std::make_unique<Update>();
            pending = std::make_unique<Update>();
            pending->generation = requested;
            pending->layout = rtbvhlayout;
            pending->geometryrevision = geometryrevision;
            pending->surfacerevision = surfacerevision;
            pending->modelrevision = modelrevision;
            pending->reuseworld = published->layout == rtbvhlayout && published->surfacerevision == surfacerevision;
            pending->reusemodels = published->layout == rtbvhlayout && published->modelrevision == modelrevision;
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
            require(REFLECTIONS, !mainmenu && reflectionsupported());
            service();
            pollbenchmark();
        }

        bool prepare()
        {
            return consumers && ready();
        }

        void cleanup()
        {
            mapchanged();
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
            return world.bytes != 0 && !uploadfailed;
        }

        bool reflectionworldonly()
        {
            return residentinstances.size() == 1 && residentinstances.front().mask == WORLD &&
                   residentinstances.front().mesh->geometry.layout == CWBVH;
        }

        bool reflectionwideblases()
        {
            return published && published->layout == CWBVH;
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
    }
}
