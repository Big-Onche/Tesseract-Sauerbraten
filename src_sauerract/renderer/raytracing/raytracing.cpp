#include "../../engine/engine.h"
#include "internal.h"

#include <chrono>
#include <cstddef>

namespace renderer
{
    namespace raytracing
    {
        static_assert(sizeof(Triangle) == 48 && offsetof(Triangle, surface) == 12 && offsetof(Triangle, surfacedata) == 28 &&
                          offsetof(Triangle, primitive) == 44, "Ray tracing triangle layout must match std430");
        static_assert(sizeof(Shading) == 40 && sizeof(ShadingVertex) == 12, "Invalid ray tracing shading layout");

        static Storage world;
        static int consumers;
        static uint revision, requested = 1, submitted;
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
               !glGenBuffers_ || !glDeleteBuffers_ || !glBindBuffer_ || !glBufferData_) return false;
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
            const LayoutData &data = scene.layouts[layout];
            const size_t nodebytes = data.words.size()*sizeof(uint), trianglebytes = scene.triangles.size()*sizeof(Triangle);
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
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(nodebytes), data.words.data(), GL_STATIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement.buffers[1]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(trianglebytes), scene.triangles.data(), GL_STATIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
            if(glGetError() != GL_NO_ERROR)
            {
                release(replacement);
                conoutf(CON_WARN, "Could not upload ray tracing world geometry");
                return false;
            }
            replacement.bytes = nodebytes + trianglebytes;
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
            if(job) job->cancelled.store(true, std::memory_order_relaxed);
            std::vector<Ray>().swap(comparisonrays);
            cancelbenchmark();
        }

        void setsurfacedata(SurfaceData read)
        {
            if(readsurface == read) return;
            readsurface = read;
            invalidate();
        }

        void worldchanged()
        {
            invalidate();
        }

        void worldready()
        {
            worldvalid = true;
            worldchanged();
        }

        void mapchanged()
        {
            worldvalid = false;
            invalidate();
            release(world);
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
            if(!scene.cancelled.load(std::memory_order_relaxed) && !scene.triangles.empty()) buildbvh(scene);
            scene.done.store(true, std::memory_order_release);
            return 0;
        }

        static void service()
        {
            if(job && job->done.load(std::memory_order_acquire))
            {
                SDL_WaitThread(worker, NULL);
                worker = NULL;
                if(job->generation == requested && !job->cancelled.load(std::memory_order_relaxed))
                {
                    if(job->comparison) benchmarkready(*job);
                    else if(job->triangles.empty()) release(world);
                    else if(upload(*job, job->layout, world) && !++revision) ++revision;
                }
                delete job;
                job = NULL;
            }

            bool comparison = !comparisonrays.empty();
            if(job || !worldvalid || mainmenu || (!comparison && ((!consumers && !ready()) || submitted == requested)) ||
               !supported()) return;
            job = new Scene;
            job->generation = requested;
            job->layout = rtbvhlayout;
            job->comparison = comparison;
            job->validate = comparison && comparisonvalidate;
            if(comparison) job->rays.swap(comparisonrays);
            else submitted = requested;
            snapshotworld(*job, readsurface);
            worker = SDL_CreateThread(buildscene, "world BVH", job);
            if(!worker)
            {
                conoutf(CON_WARN, "Could not start ray tracing worker");
                delete job;
                job = NULL;
            }
        }

        void update()
        {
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
            consumers = 0;
            checkedlimits = false;
            blocklimit = 0;
            readsurface = NULL;
        }

        bool ready()
        {
            return world.bytes != 0;
        }

        unsigned int generation()
        {
            return revision;
        }

        unsigned long long bytes()
        {
            return world.bytes;
        }

        void bindscene()
        {
            ASSERT(ready());
            bind(world);
        }
    }
}
