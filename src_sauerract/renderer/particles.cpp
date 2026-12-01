#include "../engine/engine.h"
#include "particles.h"

#include <stddef.h>

namespace renderer
{
    namespace particles
    {
        static_assert(alignof(GPUParticle) == 16 && sizeof(GPUParticle) == 64, "Invalid std430 particle stride");
        static_assert(offsetof(GPUParticle, position) == 0 && offsetof(GPUParticle, age) == 12, "Invalid particle position or age offset");
        static_assert(offsetof(GPUParticle, velocity) == 16 && offsetof(GPUParticle, lifetime) == 28, "Invalid velocity or lifetime offset");
        static_assert(offsetof(GPUParticle, color) == 32, "Invalid particle color offset");
        static_assert(offsetof(GPUParticle, size) == 48 && offsetof(GPUParticle, rotation) == 52, "Invalid size or rotation offset");
        static_assert(offsetof(GPUParticle, material) == 56 && offsetof(GPUParticle, flags) == 60, "Invalid material or flags offset");

        // Keep these binding indices in sync with gpuparticles.cfg.
        enum { POOL, ALIVE_A, ALIVE_B, DEAD, COUNTERS, NUM_BUFFERS };
        enum { MIN_CAPACITY = 1024, MAX_WORKGROUP_SIZE = 256 };

        struct PoolCounters
        {
            uint32_t aliveA, aliveB, dead, allocations;
        };

        static_assert(sizeof(PoolCounters) == 16, "Invalid std430 counter block size");
        static_assert(offsetof(PoolCounters, aliveA) == 0 && offsetof(PoolCounters, aliveB) == 4 &&
                      offsetof(PoolCounters, dead) == 8 && offsetof(PoolCounters, allocations) == 12, "Invalid counter offsets");

        struct Limits
        {
            GLint64EXT blocksize;
            GLint bindings, computeblocks, groups, workgroupsize, capacity;
        };

        static GLuint buffers[NUM_BUFFERS] = {}, initprogram = 0;
        static GLint capacitylocation = -1;
        static int capacity = 0, workgroupsize = 0;
        static bool shadersready = false;
        static char *initsource = NULL;

        static void report();
        VARFP(gpuparticles, 0, 0, 1, reinitialize());
        VARFP(gpuparticlesmax, MIN_CAPACITY, 262144, 4194304, { if(gpuparticles) reinitialize(); });
        VARFP(gpuparticlesdebug, 0, 0, 1, { if(gpuparticlesdebug && shadersready) report(); });

        static void gpuparticleinitshader(char *source)
        {
            DELETEA(initsource);
            initsource = newstring(source);
            if(shadersready && gpuparticles) reinitialize();
        }
        COMMAND(gpuparticleinitshader, "s");

        static Limits querylimits()
        {
            Limits limits = {};
            if(!shadersready || !glcomputeversion || !hasSSBO || !glMemoryBarrier_ || !glBindBufferBase_ || !glBindBufferRange_ ||
               !glGetIntegeri_v_ || !glGetInteger64v_ || !glGetInteger64i_v_) return limits;

            GLint groupx = 0, invocations = 0;
            glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &invocations);
            glGetIntegeri_v_(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &groupx);
            glGetIntegeri_v_(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &limits.groups);
            glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &limits.bindings);
            glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &limits.computeblocks);
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limits.blocksize);

            limits.workgroupsize = min(int(MAX_WORKGROUP_SIZE), min(groupx, invocations));
            if(limits.bindings < NUM_BUFFERS || limits.computeblocks < NUM_BUFFERS || limits.blocksize < GLint64EXT(sizeof(PoolCounters)) ||
               limits.workgroupsize <= 0 || limits.groups <= 0) return limits;

            GLint64EXT slots = min(limits.blocksize / GLint64EXT(sizeof(GPUParticle)), GLint64EXT(limits.groups) * limits.workgroupsize);
            limits.capacity = int(min(GLint64EXT(gpuparticlesmax), slots));
            return limits;
        }

        bool supported()
        {
            return querylimits().capacity >= MIN_CAPACITY;
        }

        bool initialized()
        {
            return capacity > 0;
        }

        static void report()
        {
            const Limits limits = querylimits();
            conoutf(CON_INIT, "[GPU Particles] Requested: %s, active: %s, rendering: legacy",
                    gpuparticles ? "GPU" : "legacy", initialized() ? "GPU pool" : "legacy");
            conoutf(CON_INIT, "[GPU Particles] Compatible: %s, compute: %s, SSBO/32-bit atomics: %s, memory barrier: %s",
                    limits.capacity >= MIN_CAPACITY ? "yes" : "no", glcomputeversion ? "yes" : "no", hasSSBO ? "yes" : "no",
                    glMemoryBarrier_ ? "yes" : "no");
            conoutf(CON_INIT, "[GPU Particles] SSBO bindings: %d, compute blocks: %d, max block: %lld bytes, max X groups: %d",
                    limits.bindings, limits.computeblocks, static_cast<long long>(limits.blocksize), limits.groups);
            if(!initialized()) return;

            int poolbytes = capacity * sizeof(GPUParticle), indexbytes = capacity * sizeof(uint32_t), counterbytes = sizeof(PoolCounters);
            conoutf(CON_INIT, "[GPU Particles] Capacity: %d (requested %d), stride: %d bytes, workgroup: %d",
                    capacity, gpuparticlesmax, int(sizeof(GPUParticle)), workgroupsize);
            conoutf(CON_INIT, "[GPU Particles] SSBO bytes: pool %d, each index list %d, counters %d. Total: %.2f MiB",
                    poolbytes, indexbytes, counterbytes, (poolbytes + 3 * indexbytes + counterbytes) / (1024.0 * 1024.0));
        }

        static void releasepool()
        {
            loopi(NUM_BUFFERS) if(buffers[i]) { glDeleteBuffers_(NUM_BUFFERS, buffers); break; }
            loopi(NUM_BUFFERS) buffers[i] = 0;
            if(initprogram) glDeleteProgram_(initprogram);
            initprogram = 0;
            capacitylocation = -1;
            capacity = workgroupsize = 0;
        }

        void cleanup()
        {
            shadersready = false;
            releasepool();
            DELETEA(initsource);
        }

        static bool fail(const char *reason)
        {
            releasepool();
            conoutf(CON_WARN, "[GPU Particles] %s. Using legacy particles.", reason);
            if(gpuparticlesdebug) report();
            return false;
        }

        static void clearerrors()
        {
            // This runs only on pool lifecycle transitions. Keep unrelated errors out of allocation and dispatch checks.
            loopi(16)
            {
                GLenum error = glGetError();
                if(error == GL_NO_ERROR) break;
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
        }

        static bool checkerror(const char *operation)
        {
            GLenum error = glGetError();
            if(error == GL_NO_ERROR) return true;
            conoutf(CON_ERROR, "[GPU Particles] %s failed (OpenGL error 0x%X)", operation, unsigned(error));
            return false;
        }

        static bool allocate(int slots)
        {
            const GLsizeiptr indexbytes = GLsizeiptr(slots) * sizeof(uint32_t);
            GLsizeiptr sizes[NUM_BUFFERS];
            sizes[POOL] = GLsizeiptr(slots) * sizeof(GPUParticle);
            sizes[ALIVE_A] = sizes[ALIVE_B] = sizes[DEAD] = indexbytes;
            sizes[COUNTERS] = sizeof(PoolCounters);
            GLint binding = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &binding);
            glGenBuffers_(NUM_BUFFERS, buffers);
            bool success = checkerror("Buffer creation");
            for(int i = 0; success && i < NUM_BUFFERS; ++i)
            {
                if(!buffers[i]) { success = false; break; }
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffers[i]);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizes[i], NULL, GL_DYNAMIC_COPY);
                success = checkerror("SSBO allocation");
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(binding));
            return success;
        }

        static bool resetpool(int slots)
        {
            struct Binding
            {
                GLint name;
                GLint64EXT offset, size;
            } previous[NUM_BUFFERS] = {};
            GLint program = 0, binding = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &binding);
            loopi(NUM_BUFFERS)
            {
                Binding &slot = previous[i];
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, i, &slot.name);
                if(slot.name)
                {
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, i, &slot.offset);
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, i, &slot.size);
                }
            }
            if(!checkerror("Saving GL bindings")) return false;

            glUseProgram_(initprogram);
            glUniform1i_(capacitylocation, slots);
            loopi(NUM_BUFFERS) glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, i, buffers[i]);
            bool success = checkerror("Binding the initialization kernel");
            if(success)
            {
                glDispatchCompute_((slots + workgroupsize - 1) / workgroupsize, 1, 1);
                // Future indirect consumers must also use GL_COMMAND_BARRIER_BIT when a kernel writes their commands.
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                success = checkerror("Initializing the particle pool");
            }

            loopi(NUM_BUFFERS)
            {
                const Binding &slot = previous[i];
                if(slot.size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, i, GLuint(slot.name), GLintptr(slot.offset), GLsizeiptr(slot.size));
                else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, i, GLuint(slot.name));
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(binding));
            glUseProgram_(GLuint(program)); // Restore the program without changing Shader::lastshader.
            return checkerror("Restoring GL bindings") && success;
        }

        bool initialize()
        {
            if(!shadersready || !gpuparticles) return false;
            if(initialized()) return true;

            clearerrors();
            const Limits limits = querylimits();
            if(!checkerror("Querying compute/SSBO limits") || limits.capacity < MIN_CAPACITY)
                return fail("Compute or SSBO requirements unmet");
            if(!initsource) return fail("Missing initialization shader in sauerract/config/glsl/gpuparticles.cfg");

            workgroupsize = limits.workgroupsize;
            defformatstring(defines, "#define GPU_PARTICLE_WORKGROUP_SIZE %d\n", workgroupsize);
            const char *version = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_compute_shader : require\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            const char *sources[] = { version, defines, initsource };
            initprogram = compilecomputeprogram("gpuparticle_init", sources, sizeof(sources) / sizeof(sources[0]));
            if(!initprogram) return fail("Could not compile or link the initialization shader");
            capacitylocation = glGetUniformLocation_(initprogram, "poolCapacity");
            if(capacitylocation < 0) return fail("Initialization shader has no poolCapacity uniform");
            if(!allocate(limits.capacity)) return fail("Could not allocate the particle pool");
            if(!resetpool(limits.capacity)) return fail("Could not initialize the particle pool");

            capacity = limits.capacity;
            if(gpuparticlesdebug) report();
            return true;
        }

        void reset()
        {
            if(!initialized()) return;
            clearerrors();
            if(!resetpool(capacity)) fail("Could not reset the particle pool");
        }

        void reinitialize()
        {
            if(!shadersready) return;
            releasepool();
            if(gpuparticles) initialize();
            else if(gpuparticlesdebug) report();
        }

        void onshadersloaded()
        {
            shadersready = true;
            if(gpuparticles) initialize();
            else if(gpuparticlesdebug) report();
        }
    }
}
