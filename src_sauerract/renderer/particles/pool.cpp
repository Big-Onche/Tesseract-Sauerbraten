#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static GLuint buffers[NUM_BUFFERS] = {};
        static int capacity = 0, workgroupsize = 0, maxdispatchgroups = 0, alive = 0;
        static bool shadowcandidatesallocated = false;
        static GLsizeiptr allocations[NUM_BUFFERS] = {};

        const GLsizeiptr (&detail::poolallocations())[NUM_BUFFERS]
        {
            return allocations;
        }

        bool initialized()
        {
            return capacity > 0;
        }

        void detail::configurepool(const Limits &limits)
        {
            workgroupsize = limits.workgroupsize;
            maxdispatchgroups = limits.groups;
        }

        void detail::activatepool(int slots)
        {
            capacity = slots;
        }

        void detail::releasepool()
        {
            loopi(NUM_BUFFERS) if(buffers[i]) { glDeleteBuffers_(NUM_BUFFERS, buffers); break; }
            loopi(NUM_BUFFERS) buffers[i] = 0;
            memset(allocations, 0, sizeof(allocations));
            shadowcandidatesallocated = false;
            capacity = workgroupsize = maxdispatchgroups = alive = 0;
        }

        const GLuint (&detail::buffernames())[NUM_BUFFERS]
        {
            return buffers;
        }

        int detail::poolcapacity()
        {
            return capacity;
        }

        int detail::poolworkgroupsize()
        {
            return workgroupsize;
        }

        int detail::pooldispatchlimit()
        {
            return maxdispatchgroups;
        }

        int detail::aliveside()
        {
            return alive;
        }

        void detail::swapalivebuffers()
        {
            alive = 1 - alive;
        }

        bool detail::allocateshadowcandidates()
        {
            if(!shadowcandidatesallocated)
            {
                clearerrors();
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffers[SHADOW_CANDIDATES]);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizeof(DispatchCommand) + GLsizeiptr(capacity)*sizeof(uint32_t), NULL, GL_DYNAMIC_DRAW);
                shadowcandidatesallocated = checkerror("Allocating the particle caster list");
                if(shadowcandidatesallocated) allocations[SHADOW_CANDIDATES] = sizeof(DispatchCommand) + GLsizeiptr(capacity)*sizeof(uint32_t);
            }
            return shadowcandidatesallocated;
        }

        void detail::clearerrors()
        {
            // This runs only on pool lifecycle transitions. Keep unrelated errors out of allocation and dispatch checks.
            loopi(16)
            {
                GLenum error = glGetError();
                if(error == GL_NO_ERROR) break;
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
        }

        bool detail::checkerror(const char *operation)
        {
            GLenum error = glGetError();
            if(error == GL_NO_ERROR) return true;
            conoutf(CON_ERROR, "[GPU Particles] %s failed (OpenGL error 0x%X)", operation, unsigned(error));
            return false;
        }

        bool detail::allocatepool(int slots)
        {
            const GLsizeiptr indexbytes = GLsizeiptr(slots) * sizeof(uint32_t);
            GLsizeiptr sizes[NUM_BUFFERS] = {};
            sizes[POOL] = GLsizeiptr(slots) * sizeof(GPUParticle);
            sizes[ALIVE_A] = sizes[ALIVE_B] = sizes[DEAD] = indexbytes;
            sizes[KEYS] = sizes[SORTED] = 2*indexbytes;
            sizes[COUNTERS] = sizeof(PoolCounters);
            sizes[REQUESTS] = MAX_REQUESTS * sizeof(QueuedEmission);
            sizes[DISPATCH] = sizeof(DispatchCommand);
            sizes[DRAW] = END_BATCHES * sizeof(DrawCommand);
            sizes[SHADOW_DRAW] = sizeof(DrawCommand);
            int sortjobs = (slots + SORT_TILE - 1)/SORT_TILE + END_BATCHES*DEPTH_BINS;
            sizes[SORT_JOBS] = (SORT_FINAL_STAGE + 1)*sizeof(DispatchCommand) + sortjobs*4*sizeof(uint32_t);
            sizes[STATS] = sizeof(PoolStats) + PROFILE_EFFECT_COUNT*sizeof(ProfileEffectCounts);
            for(int i = TRAIL_HISTORY; i <= TRAIL_SORTED; ++i) sizes[i] = trailbuffersize(Buffer(i));
            GLint binding = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &binding);
            glGenBuffers_(NUM_BUFFERS, buffers);
            bool success = checkerror("Buffer creation");
            for(int i = 0; success && i < NUM_BUFFERS; ++i)
            {
                if(!buffers[i]) { success = false; break; }
                if(!sizes[i]) continue;
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffers[i]);
                GLenum usage = i == REQUESTS ? GL_DYNAMIC_DRAW : (i == STATS ? GL_STREAM_READ : GL_DYNAMIC_COPY);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizes[i], NULL, usage);
                success = checkerror("SSBO allocation");
                if(success) allocations[i] = sizes[i];
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(binding));
            return success;
        }

        bool detail::uploaddefinitions(const Definitions &candidate)
        {
            ProfileCPUTime cpu(CPU_DEFINITIONS);
            GPUMaterial materials[MAX_MATERIALS];
            GPUEmitter emitters[MAX_EMITTERS];
            loopi(MAX_MATERIALS) materials[i] = candidate.materials[i].gpu;
            loopi(MAX_EMITTERS) emitters[i] = candidate.emitters[i].gpu;
            clearerrors();
            GLint binding = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &binding);
            GLuint replacement[2] = {};
            glGenBuffers_(2, replacement);
            bool success = replacement[0] && replacement[1] && checkerror("Creating particle definition buffers");
            if(success)
            {
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement[0]);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizeof(materials), materials, GL_STATIC_DRAW);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement[1]);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizeof(emitters), emitters, GL_STATIC_DRAW);
                success = checkerror("Uploading particle definitions");
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(binding));
            if(success)
            {
                glDeleteBuffers_(2, buffers + MATERIALS);
                buffers[MATERIALS] = replacement[0];
                buffers[EMITTERS] = replacement[1];
                allocations[MATERIALS] = sizeof(materials);
                allocations[EMITTERS] = sizeof(emitters);
            }
            else glDeleteBuffers_(2, replacement);
            return success;
        }

        detail::ProgramBindings::ProgramBindings(int count) : count(count)
        {
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
            loopi(count)
            {
                Binding &slot = previous[i];
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, i, &slot.name);
                if(slot.name)
                {
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, i, &slot.offset);
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, i, &slot.size);
                }
            }
        }

        detail::ProgramBindings::~ProgramBindings()
        {
            loopi(count)
            {
                const Binding &slot = previous[i];
                if(slot.size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, i, GLuint(slot.name), GLintptr(slot.offset), GLsizeiptr(slot.size));
                else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, i, GLuint(slot.name));
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
            glUseProgram_(GLuint(program)); // Keep the engine's Shader::lastshader valid.
        }

        void detail::bindbuffer(int binding, Buffer buffer)
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, binding, buffers[buffer]);
        }

        GLuint detail::groupcount(uint32_t count)
        {
            return (count + workgroupsize - 1) / workgroupsize;
        }

        bool detail::resetpool(int slots)
        {
            const ShaderPrograms &programs = shaderprograms();
            {
                ProgramBindings previous(NUM_BINDINGS);
                if(!checkerror("Saving GL bindings")) return false;
                glUseProgram_(programs.kernels[INITIALIZE]);
                glUniform1i_(programs.uniforms.poolcapacity, slots);
                bindbuffer(POOL_BINDING, POOL);
                bindbuffer(DEST_BINDING, DRAW);
                bindbuffer(DEAD_BINDING, DEAD);
                bindbuffer(COUNTER_BINDING, COUNTERS);
                bindbuffer(EXTRA_BINDING, DISPATCH);
                if(!checkerror("Binding the initialization kernel")) return false;
                glDispatchCompute_(groupcount(slots), 1, 1);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
                if(!checkerror("Initializing the particle pool")) return false;
            }

            resettrails();
            alive = 0;
            clearemissions();
            resetsimulation();
            resetphysicsclock();
            resetcollisions();
            return checkerror("Restoring GL bindings");
        }
    }
}
