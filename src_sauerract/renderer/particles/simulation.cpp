#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static double simulationtime = 0, batchuntil[END_BATCHES] = {};
        static bool submitted = false, batchinstant[END_BATCHES] = {};
        static int lastupdate = 0;

        void detail::resetsimulation()
        {
            removedistortionowner(NULL);
            submitted = false;
            lastupdate = lastmillis;
            simulationtime = 0;
            resettraillifetimes();
            memset(batchuntil, 0, sizeof(batchuntil));
            memset(batchinstant, 0, sizeof(batchinstant));
        }

        void detail::clearsubmission()
        {
            submitted = false;
        }

        bool detail::hassubmission()
        {
            return submitted;
        }

        bool detail::particledrawable(int batch)
        {
            return batchinstant[batch] || batchuntil[batch] > simulationtime;
        }

        bool detail::drawable(int batch)
        {
            return particledrawable(batch) || traildrawable(batch);
        }

        float detail::particlesimulationtime()
        {
            return float(simulationtime);
        }

        static void preparedispatch()
        {
            ProfileGPU profile(PROFILE_PREPARE);
            const ShaderPrograms &programs = shaderprograms();
            bindbuffer(EXTRA_BINDING, DISPATCH);
            glUseProgram_(programs.kernels[PREPARE]);
            glUniform1i_(programs.uniforms.prepareside, aliveside());
            glUniform1i_(programs.uniforms.maxdispatchgroups, pooldispatchlimit());
            glDispatchCompute_(1, 1, 1);
            if(profilecollecting) profilecountdispatch();
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
        }

        static void dispatchsimulation(GPUEnvironment &environment, double framestart, float deltatime)
        {
            const auto &buffers = buffernames();
            const ShaderPrograms &programs = shaderprograms();
            bindbuffer(EXTRA_BINDING, KEYS);
            glUseProgram_(programs.kernels[SIMULATE]);
            glUniform1i_(programs.uniforms.simulateside, aliveside());
            glUniform1f_(programs.uniforms.deltatime, deltatime);
            if(trailsavailable()) glUniform1f_(programs.trailsimclock, particlesimulationtime());
            glUniform4f_(programs.deformationsimulate, float(deformationquality()), 0, 0, 0);
            glUniform3f_(programs.uniforms.sortcamera, camera1->o.x, camera1->o.y, camera1->o.z);
            glUniform3f_(programs.uniforms.sortdirection, camdir.x, camdir.y, camdir.z);
            vec4 frustum[6];
            const vec4 axis[] = { camprojmatrix.rowx(), camprojmatrix.rowy(), camprojmatrix.rowz() };
            const vec4 w = camprojmatrix.roww();
            loopi(3)
            {
                frustum[2*i] = vec4(w).add(axis[i]);
                frustum[2*i + 1] = vec4(w).sub(axis[i]);
            }
            loopi(6) frustum[i].div(max(vec(frustum[i]).magnitude(), 1e-8f));
            glUniform4fv_(programs.uniforms.camerafrustum, 6, frustum[0].v);

            CollisionBindings collision(environment, framestart);
            setphysicsenvironment(environment);
            GLint uniformbinding = 0, indexedbinding = 0;
            GLint64EXT uniformoffset = 0, uniformsize = 0;
            glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &uniformbinding);
            glGetIntegeri_v_(GL_UNIFORM_BUFFER_BINDING, ENVIRONMENT_BINDING, &indexedbinding);
            if(indexedbinding)
            {
                glGetInteger64i_v_(GL_UNIFORM_BUFFER_START, ENVIRONMENT_BINDING, &uniformoffset);
                glGetInteger64i_v_(GL_UNIFORM_BUFFER_SIZE, ENVIRONMENT_BINDING, &uniformsize);
            }
            glBindBuffer_(GL_UNIFORM_BUFFER, buffers[ENVIRONMENT]);
            glBufferData_(GL_UNIFORM_BUFFER, sizeof(environment), &environment, GL_STREAM_DRAW);
            glBindBufferBase_(GL_UNIFORM_BUFFER, ENVIRONMENT_BINDING, buffers[ENVIRONMENT]);

            bool timed = begincollisiontiming();
            {
                ProfileGPU profile(PROFILE_SIMULATE);
                if(environment.collisionmodes & COLLISION_WORLD)
                    raytracing::dispatchindirect(0, programs.uniforms.collisionscenebase);
                else glDispatchComputeIndirect_(0);
                if(profilecollecting) profilecountdispatch();
            }
            endcollisiontiming(timed);
            setcollisiondebugframe(environment.collisiondebug && environment.collisionmodes);
            if(uniformsize)
                glBindBufferRange_(GL_UNIFORM_BUFFER, ENVIRONMENT_BINDING, GLuint(indexedbinding), GLintptr(uniformoffset), GLsizeiptr(uniformsize));
            else glBindBufferBase_(GL_UNIFORM_BUFFER, ENVIRONMENT_BINDING, GLuint(indexedbinding));
            glBindBuffer_(GL_UNIFORM_BUFFER, GLuint(uniformbinding));
        }

        void update(float seconds)
        {
            if(!initialized()) return;
            ProfileCPUTime cpu(CPU_SIMULATION);
            int64_t elapsed = max(int64_t(lastmillis) - lastupdate, int64_t(0));
            float deltatime = float(elapsed) * 0.001f;
            lastupdate = lastmillis;
            double framestart = simulationtime;
            simulationtime += deltatime;
            updateinstances(seconds);
            GPUEnvironment environment = {};
            updatephysicsclock(elapsed, environment);
            setcollisiondebugframe(false);
            if(!hasemissions() && !submitted)
            {
                raytracing::require(raytracing::PARTICLE_COLLISIONS, false);
                idlecollisionstats();
                return;
            }

            const auto &buffers = buffernames();
            const int side = aliveside();
            ProgramBindings previous(trailsavailable() ? TRAIL_BINDINGS : worldcollisionsavailable() ? WORLD_BINDINGS : NUM_BINDINGS);
            GLint dispatchbinding = 0;
            glGetIntegerv(GL_DISPATCH_INDIRECT_BUFFER_BINDING, &dispatchbinding);
            {
                ProfileGPU profile(PROFILE_UPDATE);
                if(trailsavailable()) bindbuffer(TRAIL_BINDING, TRAIL_HISTORY);
                bindbuffer(POOL_BINDING, POOL);
                bindbuffer(SOURCE_BINDING, Buffer(ALIVE_A + side));
                bindbuffer(DEST_BINDING, Buffer(ALIVE_A + (1 - side)));
                bindbuffer(DEAD_BINDING, DEAD);
                bindbuffer(COUNTER_BINDING, COUNTERS);
                bindbuffer(MATERIAL_BINDING, MATERIALS);
                bindbuffer(EMITTER_BINDING, EMITTERS);
                loopi(END_BATCHES) batchinstant[i] = false;

                if(hasemissions())
                {
                    dispatchemissions(simulationtime, batchuntil, batchinstant);
                    submitted = true;
                }

                preparedispatch();
                glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, buffers[DISPATCH]);
                dispatchsimulation(environment, framestart, deltatime);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                swapalivebuffers();
            }
            if(profilecollecting) updateprofilecensus(environment);
            {
                ProfileGPU profile(PROFILE_UPDATE);
                sortbatches();
                if(trailsavailable()) updatetrails();
            }
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, GLuint(dispatchbinding));
            collectcollisionstats();

            submitted = false;
            loopi(END_BATCHES) if(drawable(i)) { submitted = true; break; }
        }
    }
}
