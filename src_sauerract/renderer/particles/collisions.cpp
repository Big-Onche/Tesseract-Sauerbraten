#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static double collisionuntil[COLLISION_HYBRID + 1] = {};
        static bool worldcollisioncapable = false, collisiondebugframe = false, collisionworldwarning = false;

        void detail::configurecollisions(const Limits &limits)
        {
            worldcollisioncapable = limits.bindings >= WORLD_BINDINGS && limits.computeblocks >= NUM_BINDINGS + raytracing::BUFFER_COUNT &&
                                    raytracing::supported();
            if(worldcollisioncapable) raytracing::setsurfacedata(collisionsurfacedata);
        }

        void detail::resetcollisions()
        {
            raytracing::require(raytracing::PARTICLE_COLLISIONS, false);
            collisiondebugframe = false;
            memset(collisionuntil, 0, sizeof(collisionuntil));
        }

        void detail::releasecollisions()
        {
            resetcollisions();
            worldcollisioncapable = collisiondebugframe = collisionworldwarning = false;
        }

        bool detail::worldcollisionsavailable()
        {
            return worldcollisioncapable;
        }

        void detail::extendcollisionlifetime(uint32_t mode, double until)
        {
            collisionuntil[mode] = max(collisionuntil[mode], until);
        }

        void detail::setcollisiondebugframe(bool enabled)
        {
            collisiondebugframe = enabled;
        }

        bool detail::collisiondebugactive()
        {
            return collisiondebugframe;
        }

        detail::CollisionBindings::CollisionBindings(GPUEnvironment &environment, double framestart) : activeunit(0), depthbinding(0)
        {
            const ShaderPrograms &programs = shaderprograms();
            bool collisions = gpuphysics && gpuparticlecollisions;
            bool hybrid = collisions && collisionuntil[COLLISION_HYBRID] > framestart;
            usesdepth = hybrid || (collisions && collisionuntil[COLLISION_SCREEN] > framestart);
            bool usesworld = hybrid || (collisions && collisionuntil[COLLISION_WORLD] > framestart);
            GLenum depthunit = msaalight ? GL_TEXTURE3 : GL_TEXTURE2;
            depthtarget = msaalight ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            GLuint depthtexture = msaalight ? msdepthtex : gdepthtex;
            usesdepth = usesdepth && depthtexture && !drawtex && vieww > 2 && viewh > 2;
            if(usesdepth)
            {
                environment.collisionmodes |= COLLISION_SCREEN;
                glGetIntegerv(GL_ACTIVE_TEXTURE, &activeunit);
                glActiveTexture_(depthunit);
                glGetIntegerv(msaalight ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_RECTANGLE, &depthbinding);
                glBindTexture(depthtarget, depthtexture);
                glUniformMatrix4fv_(programs.uniforms.collisionview, 1, GL_FALSE, camprojmatrix.a.v);
                glUniformMatrix4fv_(programs.uniforms.collisionworld, 1, GL_FALSE, worldmatrix.a.v);
                glUniform2f_(programs.uniforms.collisionviewport, float(vieww), float(viewh));
                glUniform3f_(programs.uniforms.collisiondepthscale, -float(farplane), -farplane/255.0f, -farplane/(255.0f*255.0f));
                glUniform1i_(programs.uniforms.collisiondepthmode, gdepthformat | (msaalight ? 4 : 0));
            }
            bool needsworld = usesworld && worldcollisioncapable;
            raytracing::require(raytracing::PARTICLE_COLLISIONS, needsworld);
            if(needsworld && raytracing::prepare())
            {
                collisionworldwarning = false;
                environment.collisionmodes |= COLLISION_WORLD;
                environment.worldrevision = raytracing::generation();
            }
            else if(usesworld && !collisionworldwarning)
            {
                conoutf(CON_WARN, "[GPU Particles] World collision BVH unavailable. World mode has no contacts and hybrid can only use depth.");
                collisionworldwarning = true;
            }
            environment.collisiondebug = gpuparticlecollisiondebug;
        }

        detail::CollisionBindings::~CollisionBindings()
        {
            if(usesdepth)
            {
                glBindTexture(depthtarget, GLuint(depthbinding));
                glActiveTexture_(GLenum(activeunit));
            }
        }
    }
}
