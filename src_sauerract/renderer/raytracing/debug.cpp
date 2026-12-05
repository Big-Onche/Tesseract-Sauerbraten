#include "../../engine/engine.h"
#include "internal.h"
#include "../profiler.h"

namespace renderer
{
    namespace raytracing
    {
        VAR(rtdebug, 0, 0, 13);
        VAR(rtdebugresolution, 64, 384, 1024);
        FVAR(rtdebuglodbias, -8.0f, 0.0f, 8.0f);

        static GLuint program, image;
        static int width, height;
        static bool attempted;

        struct StorageBinding
        {
            GLint name;
            GLint64EXT offset, size;

            void save(uint index)
            {
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, index, &name);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, index, &offset);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, index, &size);
            }

            void restore(uint index) const
            {
                if(name && size > 0) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, index, GLuint(name), GLintptr(offset), GLsizeiptr(size));
                else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, GLuint(name));
            }
        };

        static bool loaddebug()
        {
            if(attempted) return program != 0;
            attempted = true;
            if(!execfile("sauerract/config/glsl/raytracing/debug.cfg")) return false;
            const char *source = getalias("rtdebugsource");
            if(!source || !*source) return false;
            const char *sources[] = { "#version 430\n", source };
            program = compilecomputeprogram("rtdebug", sources, 2);
            return program != 0;
        }

        static bool prepareimage(int w, int h)
        {
            if(image && w == width && h == height) return true;
            if(!image) glGenTextures(1, &image);
            if(!image) return false;
            glBindTexture(GL_TEXTURE_RECTANGLE, image);
            glTexImage2D(GL_TEXTURE_RECTANGLE, 0, GL_RGBA32F, w, h, 0, GL_RGBA, GL_FLOAT, NULL);
            glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            if(glGetError() != GL_NO_ERROR) return false;
            width = w;
            height = h;
            return true;
        }

        bool debugview()
        {
            require(SURFACE_DEBUG, rtdebug && !mainmenu && supported());
            if(!rtdebug || mainmenu || hudw <= 0 || hudh <= 0 || !hasCompute || !glBindBufferRange_) return false;
            uint batches = preparematerials();
            if(!batches || !loaddebug() || !setdebugshader("hudrect")) return false;

            GLint active, oldrect, oldprogram, oldstorage;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glActiveTexture_(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &oldrect);
            int largest = max(hudw, hudh);
            if(!prepareimage(max(1, rtdebugresolution*hudw/largest), max(1, rtdebugresolution*hudh/largest)))
            {
                glBindTexture(GL_TEXTURE_RECTANGLE, GLuint(oldrect));
                glActiveTexture_(GLenum(active));
                hudshader->set();
                return false;
            }

            glGetIntegerv(GL_CURRENT_PROGRAM, &oldprogram);
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &oldstorage);
            StorageBinding storage[MATERIAL_BINDING_COUNT - NODE_BINDING];
            loopi(MATERIAL_BINDING_COUNT - NODE_BINDING) storage[i].save(NODE_BINDING + i);
            GLint textures[MATERIAL_TEXTURE_UNITS], samplers[MATERIAL_TEXTURE_UNITS] = {};
            loopi(MATERIAL_TEXTURE_UNITS)
            {
                glActiveTexture_(GL_TEXTURE0 + i);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures[i]);
                if(glBindSampler_) glGetIntegerv(GL_SAMPLER_BINDING, &samplers[i]);
            }
            GLint imagebinding, imagelevel, imagelayered, imagelayer, imageaccess, imageformat;
            glGetIntegeri_v_(GL_IMAGE_BINDING_NAME, 0, &imagebinding);
            glGetIntegeri_v_(GL_IMAGE_BINDING_LEVEL, 0, &imagelevel);
            glGetIntegeri_v_(GL_IMAGE_BINDING_LAYERED, 0, &imagelayered);
            glGetIntegeri_v_(GL_IMAGE_BINDING_LAYER, 0, &imagelayer);
            glGetIntegeri_v_(GL_IMAGE_BINDING_ACCESS, 0, &imageaccess);
            glGetIntegeri_v_(GL_IMAGE_BINDING_FORMAT, 0, &imageformat);

            glUseProgram_(program);
            glUniformMatrix4fv_(glGetUniformLocation_(program, "rtInverseViewProjection"), 1, GL_FALSE, invcamprojmatrix.a.v);
            glUniform3fv_(glGetUniformLocation_(program, "rtCamera"), 1, camera1->o.v);
            glUniform2f_(glGetUniformLocation_(program, "rtClip"), nearplane, float(farplane));
            glUniform1i_(glGetUniformLocation_(program, "rtDebugMode"), rtdebug);
            glUniform1f_(glGetUniformLocation_(program, "rtDebugBias"), rtdebuglodbias);
            GLint first = glGetUniformLocation_(program, "rtFirstBatch"), last = glGetUniformLocation_(program, "rtLastBatch");
            bindscene(glGetUniformLocation_(program, "rtSceneBase"));
            glBindImageTexture_(0, image, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA32F);
            for(uint batch = 0; batch < batches; ++batch)
            {
                bindmaterialbatch(program, batch);
                glUniform1i_(first, batch == 0);
                glUniform1i_(last, batch + 1 == batches);
                profiling::Scope profile(profiling::RT_TRAVERSAL);
                glDispatchCompute_((width + 7)/8, (height + 7)/8, 1);
                glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | (batch + 1 == batches ? GL_TEXTURE_FETCH_BARRIER_BIT : 0));
            }

            glUseProgram_(GLuint(oldprogram));
            glBindImageTexture_(0, GLuint(imagebinding), imagelevel, GLboolean(imagelayered), imagelayer,
                                imagebinding ? GLenum(imageaccess) : GL_READ_ONLY, imagebinding ? GLenum(imageformat) : GL_R8);
            loopi(MATERIAL_BINDING_COUNT - NODE_BINDING) storage[i].restore(NODE_BINDING + i);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(oldstorage));
            loopi(MATERIAL_TEXTURE_UNITS)
            {
                glActiveTexture_(GL_TEXTURE0 + i);
                glBindTexture(GL_TEXTURE_2D, GLuint(textures[i]));
                if(glBindSampler_) glBindSampler_(i, GLuint(samplers[i]));
            }

            glActiveTexture_(GL_TEXTURE0);
            if(glBindSampler_) glBindSampler_(0, 0);
            glBindTexture(GL_TEXTURE_RECTANGLE, image);
            gle::colorf(1, 1, 1);
            debugquad(0, 0, hudw, hudh, 0, 0, width, height);
            glBindTexture(GL_TEXTURE_RECTANGLE, GLuint(oldrect));
            if(glBindSampler_) glBindSampler_(0, GLuint(samplers[0]));
            glActiveTexture_(GLenum(active));
            hudshader->set();
            return true;
        }

        void releasedebug()
        {
            if(image) glDeleteTextures(1, &image);
            if(program) glDeleteProgram_(program);
            image = program = 0;
            width = height = 0;
            attempted = false;
        }
    }
}
