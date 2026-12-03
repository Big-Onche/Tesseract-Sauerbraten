#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static bool shadersready = false;

        bool detail::shadersloaded()
        {
            return shadersready;
        }

        Limits detail::querylimits()
        {
            Limits limits = {};
            if(!shadersready || !glcomputeversion || !hasSSBO || !hasUBO || !glMemoryBarrier_ || !glDispatchComputeIndirect_ ||
               !glDrawArraysIndirect_ || !glBindBufferBase_ || !glBindBufferRange_ || !glGetIntegeri_v_ || !glGetInteger64v_ || !glGetInteger64i_v_ ||
               !glGenVertexArrays_ || !glBindVertexArray_ || !glDeleteVertexArrays_ || !glEnablei_ || !glDisablei_ ||
               !glBlendFuncSeparatei_ || !glBlendEquationSeparatei_) return limits;

            GLint groupx = 0, invocations = 0;
            glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &invocations);
            glGetIntegeri_v_(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &groupx);
            glGetIntegeri_v_(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &limits.groups);
            glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &limits.bindings);
            glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &limits.computeblocks);
            glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, &limits.vertexblocks);
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limits.blocksize);

            limits.workgroupsize = min(int(MAX_WORKGROUP_SIZE), min(groupx, invocations));
            if(limits.bindings < NUM_BINDINGS || limits.computeblocks < NUM_BINDINGS || limits.vertexblocks < 5 ||
               limits.blocksize < GLint64EXT(MAX_REQUESTS * sizeof(QueuedEmission)) ||
               limits.workgroupsize <= 0 || limits.groups <= 0) return limits;

            GLint64EXT slots = min(limits.blocksize / GLint64EXT(sizeof(GPUParticle)), GLint64EXT(limits.groups) * limits.workgroupsize);
            limits.capacity = int(min(GLint64EXT(gpuparticlesmax), slots));
            return limits;
        }

        bool supported()
        {
            return querylimits().capacity >= MIN_CAPACITY;
        }

        void detail::releasebackend()
        {
            releaseprofiler();
            releasestatsfence();
            cleanuptransparency();
            cleanupdistortion();
            releasepool();
            disabletrails();
            releaseprograms();
            releaseshadows();
            releaselighting();
            releasedeformationnoise();
            releasequeries();
            releasevao();
            clearemissions();
            clearsubmission();
            releasecollisions();
        }

        void cleanup()
        {
            shadersready = false;
            releasebackend();
            releasedefinitiontextures();
            releaseshadersources();
        }

        static bool fail(const char *reason)
        {
            releasebackend();
            conoutf(CON_WARN, "[GPU Particles] %s. Using legacy particles.", reason);
            if(gpuparticlesdebug) report();
            return false;
        }

        bool initialize()
        {
            if(!shadersready || !gpuparticles) return false;
            if(initialized()) return true;

            clearerrors();
            const Limits limits = querylimits();
            if(!checkerror("Querying compute/SSBO limits") || limits.capacity < MIN_CAPACITY)
                return fail("Compute, indirect drawing, or SSBO requirements unmet");

            configurepool(limits);
            configurecollisions(limits);
            configuretrails(limits);
            if(!compileprograms())
            {
                if(!trailsavailable()) return fail("Could not compile or link the particle shaders");
                releaseprograms();
                disabletrails();
                if(!compileprograms()) return fail("Could not compile or link the particle shaders");
                conoutf(CON_WARN, "[GPU Particles] Trail shaders unavailable. Running the GPU backend without trails.");
            }
            if(!createvao()) return fail("Could not create the billboard VAO");
            if(!ensuredefinitions()) return fail("Could not load particle definitions");
            if(!ensurematerialtextures()) return fail("Could not load particle textures");
            if(!allocatepool(limits.capacity))
            {
                if(!trailsavailable()) return fail("Could not allocate the particle pool");
                releasepool();
                releaseprograms();
                configurepool(limits);
                disabletrails();
                if(!compileprograms() || !allocatepool(limits.capacity)) return fail("Could not allocate the particle pool");
                conoutf(CON_WARN, "[GPU Particles] Trail pool allocation failed. Running the GPU backend without trails.");
            }
            if(!uploaddefinitions(currentdefinitions())) return fail("Could not upload particle definitions");
            if(!resetpool(limits.capacity)) return fail("Could not initialize the particle pool");

            initstats();
            activatepool(limits.capacity);
            if(gpuparticlesdebug) report();
            return true;
        }

        void reset()
        {
            if(!initialized()) return;
            profileinvalidatecounters();
            clearerrors();
            if(!resetpool(poolcapacity())) fail("Could not reset the particle pool");
        }

        void reinitialize()
        {
            if(!shadersready) return;
            clearparticlebatches();
            releasebackend();
            if(gpuparticles) initialize();
            else if(gpuparticlesdebug) report();
        }

        void onshadersloaded()
        {
            shadersready = true;
            if(gpuparticles) initialize();
            else
            {
                ensuredefinitions();
                if(gpuparticlesdebug) report();
            }
        }
    }
}
