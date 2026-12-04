#include "../../engine/engine.h"
#include "../../engine/geometryprofile.h"
#include "internal.h"

#include <cstddef>

namespace renderer
{
    namespace raytracing
    {
        static_assert(sizeof(Node) == 32 && offsetof(Node, firstorescape) == 12 && offsetof(Node, count) == 28,
                      "Ray tracing node layout must match std430");
        static_assert(sizeof(Triangle) == 48 && offsetof(Triangle, surface) == 12 && offsetof(Triangle, surfacedata) == 28 &&
                          offsetof(Triangle, c) == 32,
                      "Ray tracing triangle layout must match std430");

        static GLuint buffers[BUFFER_COUNT] = {};
        static int consumers = 0;
        static uint revision = 0;
        static size_t uploadedbytes = 0;
        static GLint64EXT blocklimit = 0;
        static bool checkedlimits = false, dirty = true;
        static SurfaceData readsurface = NULL;

        bool supported()
        {
            if(glcomputeversion < 430 || !hasSSBO || !glBindBufferBase_ || !glGetInteger64v_ ||
               !glGenBuffers_ || !glDeleteBuffers_ || !glBindBuffer_ || !glBufferData_) return false;
            if(!checkedlimits)
            {
                GLint bindings = 0, blocks = 0;
                glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
                if(bindings >= BINDING_COUNT && blocks >= BUFFER_COUNT)
                    glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &blocklimit);
                checkedlimits = true;
            }
            return blocklimit > 0;
        }

        static void release()
        {
            if(buffers[0] || buffers[1]) glDeleteBuffers_(BUFFER_COUNT, buffers);
            buffers[0] = buffers[1] = 0;
            uploadedbytes = 0;
        }

        void require(Consumer consumer, bool enabled)
        {
            if(enabled) consumers |= consumer;
            else if(consumers & consumer)
            {
                consumers &= ~consumer;
                if(!consumers)
                {
                    release();
                    dirty = true;
                }
            }
        }

        void setsurfacedata(SurfaceData read)
        {
            if(readsurface == read) return;
            readsurface = read;
            dirty = true;
        }

        void worldchanged()
        {
            dirty = true;
        }

        bool prepare()
        {
            if(!consumers || !supported()) return false;
            if(!dirty) return ready();
            dirty = false;

            geometryprofile::timer build(geometryprofile::RAY_TRACING, valist.length());
            Scene scene;
            extractworld(scene, readsurface);
            if(scene.triangles.empty())
            {
                release();
                return false;
            }

            size_t trianglebytes = size_t(scene.triangles.length())*sizeof(Triangle);
            if(trianglebytes > size_t(blocklimit))
            {
                release();
                conoutf(CON_WARN, "Ray tracing world triangles exceed the shader storage block limit");
                return false;
            }
            buildbvh(scene);
            size_t nodebytes = size_t(scene.nodes.length())*sizeof(Node);
            if(nodebytes > size_t(blocklimit))
            {
                release();
                conoutf(CON_WARN, "Ray tracing world BVH exceeds the shader storage block limit");
                return false;
            }

            GLint previous = 0;
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
            {
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
            if(!buffers[0]) glGenBuffers_(BUFFER_COUNT, buffers);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffers[0]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(nodebytes), scene.nodes.getbuf(), GL_STATIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffers[1]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(trianglebytes), scene.triangles.getbuf(), GL_STATIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
            if(glGetError() != GL_NO_ERROR)
            {
                release();
                conoutf(CON_WARN, "Could not upload ray tracing world geometry");
                return false;
            }

            uploadedbytes = nodebytes + trianglebytes;
            if(!++revision) ++revision;
            return true;
        }

        void cleanup()
        {
            release();
            consumers = 0;
            dirty = true;
            checkedlimits = false;
            blocklimit = 0;
            readsurface = NULL;
        }

        bool ready()
        {
            return !dirty && uploadedbytes != 0;
        }

        unsigned int generation()
        {
            return revision;
        }

        unsigned long long bytes()
        {
            return uploadedbytes;
        }

        const GLuint *scenebuffers()
        {
            return buffers;
        }
    }
}
