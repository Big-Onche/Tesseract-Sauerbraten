#include "../../engine/engine.h"
#include "../lighting/lights.h"
#include "particles.h"

extern GlobalShaderParamState *getglobalparam(const char *name);

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static constexpr int LIGHT_TILE = 64, LIGHT_TEXTURE_WIDTH = 256, MAX_FRAME_LIGHTS = 4096;
        static_assert(sizeof(Light) == 10 * sizeof(vec4), "Invalid particle light texture layout");
        static_assert(MAX_FRAME_LIGHTS <= (1 << 12), "Particle tile entries reserve 12 bits for the light index");

        static GLuint lighttexture = 0;
        static bool lightsactive, wantsforward;
        static int lighttilesx, lighttilesy, tilesstride, lighttexrows;
        static std::vector<Light> framelights;
        static std::vector<vec4> lightdata;
        static std::vector<std::vector<uint>> lightoverflow;

        int detail::lightingmode(const GPUMaterial &material)
        {
            if(!gpuparticleslighting || !gpuparticleslightingquality || !material.lightquality || material.blend == BLEND_MULTIPLY)
                return LIGHT_UNLIT;
            return material.lighting;
        }

        bool detail::castsopticalshadow(const GPUMaterial &m)
        {
            return gpuparticleshadows && (m.opticalflags & 4) && m.density > 0 && m.shadowdensity > 0 && m.thickness > 0 &&
                m.absorption + m.scattering > 0;
        }

        static uint lightdepthbin(float depth)
        {
            return uint(clamp(int(4.0f*log2f(max(depth, 1.0f))), 0, 63));
        }

        void addlight(const Light &light, const vec4 &bounds, const vec &origin, float radius)
        {
            if(!wantsforward || framelights.size() >= MAX_FRAME_LIGHTS) return;
            int x1 = clamp(int(floorf((bounds.x*0.5f + 0.5f)*vieww / LIGHT_TILE)), 0, lighttilesx - 1);
            int y1 = clamp(int(floorf((bounds.y*0.5f + 0.5f)*viewh / LIGHT_TILE)), 0, lighttilesy - 1);
            int x2 = clamp(int(floorf((bounds.z*0.5f + 0.5f)*vieww / LIGHT_TILE)), 0, lighttilesx - 1);
            int y2 = clamp(int(floorf((bounds.w*0.5f + 0.5f)*viewh / LIGHT_TILE)), 0, lighttilesy - 1);
            const float center = vec(origin).sub(camera1->o).dot(camdir);
            const float extent = radius + 1e-4f*(abs(center) + radius + 1.0f);
            // A float stores the 12-bit index and both 6-bit depth bounds exactly.
            const uint entry = uint(framelights.size()) | (lightdepthbin(center - extent) << 12) | (lightdepthbin(center + extent) << 18);
            for(int y = y1; y <= y2; ++y) for(int x = x1; x <= x2; ++x)
            {
                const int tileindex = y*lighttilesx + x;
                vec4 *tile = &lightdata[tileindex*tilesstride];
                const int count = int(tile[0].y);
                if(count < gpuparticlesmaxlights)
                {
                    tile[1 + count/4][count%4] = float(entry);
                    tile[0].y = float(count + 1);
                }
                else lightoverflow[tileindex].push_back(entry);
                tile[0].x += 1;
            }
            framelights.push_back(light);
        }

        static void packlightoverflow()
        {
            const size_t limit = min(size_t(hwtexsize)*LIGHT_TEXTURE_WIDTH, size_t(1) << 24);
            for(size_t i = 0; i < lightoverflow.size(); ++i)
            {
                const auto &overflow = lightoverflow[i];
                if(overflow.empty()) continue;
                const size_t start = lightdata.size(), texels = (overflow.size() + 3)/4;
                if(start + texels > limit)
                {
                    // This tile can still shade from the full frame list using the usual per-light range tests.
                    lightdata[i*tilesstride] = vec4(float(framelights.size()), 0, -1, 0);
                    continue;
                }
                lightdata[i*tilesstride].z = float(start);
                lightdata.resize(start + texels, vec4(0, 0, 0, 0));
                for(size_t j = 0; j < overflow.size(); ++j) lightdata[start + j/4][j%4] = overflow[j];
            }
        }

        size_t detail::lightingbytes()
        {
            return lighttexture ? size_t(LIGHT_TEXTURE_WIDTH)*lighttexrows*sizeof(vec4) : 0;
        }

        bool needslocalpointshadows()
        {
            if(!initialized() || !hassubmission()) return false;
            const bool optical = gpuparticleshadowmaxlights > 0 && gpuparticleshadowquality == 3;
            const Definitions &definitions = currentdefinitions();
            loopi(END_BATCHES) if(drawable(i))
            {
                int material = batchmaterial(i, definitions);
                if(material < 0) continue;
                const GPUMaterial &m = definitions.materials[material].gpu;
                if(lightingmode(m) >= LIGHT_DIFFUSE || (optical && castsopticalshadow(m))) return true;
            }
            return false;
        }

        void preparelighting()
        {
            ProfileCPUTime cpu(CPU_RENDER);
            lightsactive = wantsforward = false;
            resetshadowframe();
            if(!initialized() || !hassubmission()) return;

            const Definitions &definitions = currentdefinitions();
            bool wantscasters = false, deformedcasters = false;
            loopi(END_BATCHES) if(drawable(i))
            {
                int material = batchmaterial(i, definitions);
                if(material < 0) continue;
                const GPUMaterial &m = definitions.materials[material].gpu;
                wantsforward |= lightingmode(m) >= LIGHT_DIFFUSE;
                bool casts = castsopticalshadow(m);
                wantscasters |= casts;
                deformedcasters |= casts && m.deformation;
            }
            if(!wantsforward && !wantscasters) return;
            beginshadowcollection(wantscasters);
            framelights.clear();
            lighttilesx = max((vieww + LIGHT_TILE - 1)/LIGHT_TILE, 1);
            lighttilesy = max((viewh + LIGHT_TILE - 1)/LIGHT_TILE, 1);
            tilesstride = 1 + (gpuparticlesmaxlights + 3)/4;
            const int tilecount = lighttilesx*lighttilesy, tiletexels = tilecount*tilesstride;
            if(wantsforward)
            {
                lightdata.assign(tiletexels, vec4(0, 0, 0, 0));
                lightoverflow.resize(tilecount);
                for(auto &overflow : lightoverflow) overflow.clear();
            }
            collectlighting(wantsforward, wantscasters && gpuparticleshadowquality >= 2 && gpuparticleshadowmaxlights > 0);
            if(wantsforward && !framelights.empty())
            {
                constexpr int fields = sizeof(Light)/sizeof(vec4);
                lightdata.resize(tiletexels + framelights.size()*fields);
                memcpy(lightdata.data() + tiletexels, framelights.data(), framelights.size()*sizeof(Light));
                packlightoverflow();
                const int rows = int((lightdata.size() + LIGHT_TEXTURE_WIDTH - 1)/LIGHT_TEXTURE_WIDTH);
                lightdata.resize(rows*LIGHT_TEXTURE_WIDTH, vec4(0, 0, 0, 0));
                ProfileGPU profile(PROFILE_LIGHT_UPLOAD);
                GLint binding = 0;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
                if(!lighttexture) glGenTextures(1, &lighttexture);
                glBindTexture(GL_TEXTURE_2D, lighttexture);
                if(rows != lighttexrows)
                {
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, LIGHT_TEXTURE_WIDTH, rows, 0, GL_RGBA, GL_FLOAT, lightdata.data());
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    lighttexrows = rows;
                }
                else glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, LIGHT_TEXTURE_WIDTH, rows, GL_RGBA, GL_FLOAT, lightdata.data());
                glBindTexture(GL_TEXTURE_2D, binding);
                lightsactive = true;
            }
            if(wantscasters) rendershadowmap(deformedcasters);
        }

        void detail::releaselighting()
        {
            if(lighttexture) glDeleteTextures(1, &lighttexture);
            lighttexture = 0;
            lighttexrows = 0;
            lightsactive = wantsforward = false;
        }

        void detail::bindlighttiles()
        {
            glActiveTexture_(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, lightsactive ? lighttexture : 0);
        }

        void detail::uploadlightingglobals(int cascades, int hints, int filter, bool rectangle)
        {
            const ShaderPrograms &programs = shaderprograms();
            const float *sun = getglobalparam("sunlightcolor")->fval;
            float scale = moonlight.iszero() ? gpuparticlesunscale : 1.0f;
            glUniform3f_(programs.uniforms.suncolor, sun[0]*scale, sun[1]*scale, sun[2]*scale);

            const struct
            {
                const char *name;
                int width, count;
            } params[] =
            {
                { "lightscale", 4, 1 }, { "sunlightdir", 3, 1 },
                { "skylf", 3, 1 }, { "skyrt", 3, 1 }, { "skybk", 3, 1 }, { "skyft", 3, 1 }, { "skydn", 3, 1 }, { "skyup", 3, 1 },
                { "skyfront", 2, 1 }, { "skyambientparams", 2, 1 }, { "skyocclscale", 3, 1 }, { "skyoccloffset", 3, 1 },
                { "csmmatrix", 9, cascades > 0 }, { "csmtc", 4, cascades }, { "csmoffset", 3, cascades }, { "csmz", 2, cascades > 0 },
                { "shadowatlasscale", 2, 1 }, { "rhtc", 4, hints }, { "rhbounds", 1, hints > 0 }, { "giscale", 1, hints > 0 },
                { "skylightcolor", 3, hints > 0 }, { "particleShadowBasis", 9, 1 }, { "particleShadowDepth", 2, 1 },
                { "particleShadowSettings", 4, 1 }, { "particleShadowSampling", 3, 1 }, { "particleShadowSun", 4, MAX_SUN_SHADOWS },
                { "particleShadowLocalA", 4, 8 }, { "particleShadowLocalB", 4, 8 }
            };
            for(const auto &p : params)
            {
                if(!p.count) continue;
                const float *data = getglobalparam(p.name)->fval;
                GLint location = glGetUniformLocation_(programs.drawprogram, p.name);
                switch(p.width)
                {
                    case 1: glUniform1f_(location, data[0]); break;
                    case 2: glUniform2fv_(location, p.count, data); break;
                    case 3: glUniform3fv_(location, p.count, data); break;
                    case 4: glUniform4fv_(location, p.count, data); break;
                    case 9: glUniformMatrix3fv_(location, p.count, GL_FALSE, data); break;
                }
            }
            glUniform2f_(programs.uniforms.viewport, vieww, viewh);
            glUniform4f_(glGetUniformLocation_(programs.drawprogram, "particleGrid"), lighttilesx, lighttilesy, lightsactive ? tilesstride : 0,
                         lighttilesx*lighttilesy*tilesstride);
            glUniform3f_(glGetUniformLocation_(programs.drawprogram, "particleLightDepthDirection"), camdir.x, camdir.y, camdir.z);
            glUniform4f_(glGetUniformLocation_(programs.drawprogram, "particleLightingSettings"), cascades, hints, filter, rectangle);
            glUniform1i_(glGetUniformLocation_(programs.drawprogram, "particleLightingDebug"), gpuparticleslightingdebug);
            glUniform1i_(glGetUniformLocation_(programs.drawprogram, "particleSelfShadows"), gpuparticleselfshadows && gpuparticleshadowquality >= 2);
        }
    }
}
