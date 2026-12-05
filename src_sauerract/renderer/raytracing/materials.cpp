#include "../../engine/engine.h"
#include "../renderer.h"
#include "internal.h"

#include <algorithm>

namespace renderer
{
    namespace raytracing
    {
        enum TextureRole { DIFFUSE, NORMAL, GLOW, COVERAGE, DETAIL_DIFFUSE, DETAIL_NORMAL, DECAL, SPECULAR, TEXTURE_ROLES };
        enum MaterialFlags { MODEL = 1, TRIPLANAR = 2, PACKED_SPECULAR = 4, ALPHA_RED = 8, DETAIL = 16, DECAL_ALPHA = 32, ALPHA_RGB = 64 };

        struct Material
        {
            uint maps[TEXTURE_ROLES] = {};
            vec4 colorcutoff = vec4(1, 1, 1, -1), glow = vec4(1, 1, 1, 0), pulse = vec4(0, 0, 0, 0);
            vec4 legacy = vec4(1, 0, 1, 1), uvs = vec4(1, 0, 0, 0), uvt = vec4(0, 1, 0, 0);
            vec4 triscale = vec4(1, 1, 1, 1), tribias = vec4(0.3f, 0.3f, 0.3f, 0);
            uint info[4] = {};
        };

        static_assert(sizeof(Material) == 176, "Ray tracing material layout must match std430");

        struct MaterialBatch
        {
            uint first, end, count;
            GLuint textures[MATERIAL_TEXTURE_UNITS];
        };

        static std::vector<MaterialSource> surfaces;
        static std::vector<Material> uploaded, records;
        static std::vector<MaterialBatch> batches;
        static GLuint buffer;
        static GLint64EXT materiallimit;
        static bool checkedlimits;

        static Texture *slottexture(const Slot &slot, int type)
        {
            int index = slot.findtextype(1 << type);
            return index >= 0 ? slot.sts[index].t : NULL;
        }

        static int authoredstage(const Slot &slot, int type)
        {
            loopv(slot.sts) if(slot.sts[i].type == type) return i;
            return -1;
        }

        static GLuint textureid(const Texture *texture)
        {
            return texture && texture != notexture && !(texture->type & Texture::STUB) && (texture->type & Texture::TYPE) == Texture::IMAGE
                ? texture->id : 0;
        }

        static void assignmap(Material &material, int role, const Texture *texture)
        {
            material.maps[role] = textureid(texture);
        }

        static const float *parameter(VSlot &vslot, const char *name)
        {
            const char *key = getshaderparamname(name, false);
            return key ? findslotparam(vslot, key) : NULL;
        }

        static vec2 projectionscale(const VSlot &vslot, const Texture *diffuse)
        {
            if(!diffuse) diffuse = notexture;
            const float scale = TEX_SCALE/max(vslot.scale, 1e-6f);
            return vec2(scale/max(diffuse ? diffuse->xs : 1, 1), scale/max(diffuse ? diffuse->ys : 1, 1));
        }

        static void worldmaterial(uint surface, Material &material)
        {
            VSlot &vslot = lookupvslot(surface);
            Slot &slot = *vslot.slot;
            Texture *diffuse = slottexture(slot, TEX_DIFFUSE), *normal = slottexture(slot, TEX_NORMAL);
            assignmap(material, DIFFUSE, diffuse);
            assignmap(material, NORMAL, normal);
            assignmap(material, GLOW, slottexture(slot, TEX_GLOW));
            material.colorcutoff = vec4(vslot.colorscale, -1);
            material.legacy.z = vslot.alphafront;
            material.legacy.w = vslot.alphaback;
            if(const float *gloss = parameter(vslot, "gloss")) material.legacy.x = gloss[0];
            if(const float *spec = parameter(vslot, "specscale")) material.legacy.y = spec[0];
            if(const float *glow = parameter(vslot, "glowcolor")) material.glow = vec4(vec(glow), 0);
            if(const float *pulse = parameter(vslot, "pulseglowcolor")) material.pulse = vec4(vec(pulse), 0);
            if(const float *speed = parameter(vslot, "pulseglowspeed")) material.pulse.w = speed[0];
            if(const float *bias = parameter(vslot, "triplanarbias")) material.tribias = vec4(vec(bias), 0);

            int alpha = authoredstage(slot, TEX_ALPHA), spec = authoredstage(slot, TEX_SPEC);
            if(alpha >= 0)
            {
                const Slot::Tex &mask = slot.sts[alpha];
                if(slot.sts.inrange(mask.combined))
                {
                    Texture *packed = slot.sts[mask.combined].t;
                    if(packed && (packed->type & Texture::ALPHA)) assignmap(material, COVERAGE, packed);
                }
                else
                {
                    assignmap(material, COVERAGE, mask.t);
                    if(mask.t && mask.t->bpp < 3) material.info[1] |= ALPHA_RED;
                    else if(mask.t && !(mask.t->type & Texture::ALPHA)) material.info[1] |= ALPHA_RGB;
                }
                // World alpha maps represent coverage. Fully uncovered texels can be skipped.
                if(material.maps[COVERAGE]) material.colorcutoff.w = 0;
            }
            if(spec >= 0)
            {
                if(slot.sts.inrange(slot.sts[spec].combined) && slot.sts[slot.sts[spec].combined].type == TEX_DIFFUSE)
                    material.info[1] |= PACKED_SPECULAR;
                else assignmap(material, SPECULAR, slot.sts[spec].t);
            }

            vec2 s, t;
            texrotationmatrix(vslot.rotation, s, t);
            vec2 offset = texrotationoffset(vslot, s, t), scale = projectionscale(vslot, diffuse);
            const Texture *size = diffuse ? diffuse : notexture;
            material.uvs = vec4(vec2(s).mul(scale.x), -offset.x/max(size ? size->xs : 1, 1), s.dot(vslot.scroll));
            material.uvt = vec4(vec2(t).mul(scale.y), -offset.y/max(size ? size->ys : 1, 1), t.dot(vslot.scroll));
            material.triscale = vec4(scale.x, scale.y, scale.x, scale.y);
            if(slot.shader && (slot.shader->type & SHADER_TRIPLANAR))
            {
                material.info[1] |= TRIPLANAR;
                if(vslot.detail && slot.shader->name && strstr(slot.shader->name, "detail"))
                {
                    VSlot &detail = lookupvslot(vslot.detail);
                    Texture *detaildiffuse = slottexture(*detail.slot, TEX_DIFFUSE);
                    assignmap(material, DETAIL_DIFFUSE, detaildiffuse);
                    assignmap(material, DETAIL_NORMAL, slottexture(*detail.slot, TEX_NORMAL));
                    vec2 detailscale = projectionscale(detail, detaildiffuse);
                    material.triscale.z = detailscale.x;
                    material.triscale.w = detailscale.y;
                    material.info[1] |= DETAIL;
                }
            }
        }

        static void modelmaterial(const MaterialSource &source, Material &material)
        {
            material.info[1] |= MODEL;
            model *m = source.name.empty() ? NULL : loadmodel(source.name.c_str());
            const BIH *bih = m ? m->bih : NULL;
            if(!bih || source.mesh >= bih->nummeshes) return;
            const BIH::mesh &mesh = bih->meshes[source.mesh];
            if(!mesh.readsurface)
            {
                assignmap(material, DIFFUSE, mesh.tex);
                return;
            }

            BIH::surface skin = mesh.readsurface(mesh.skin);
            assignmap(material, DIFFUSE, skin.diffuse);
            assignmap(material, NORMAL, skin.normal);
            assignmap(material, GLOW, skin.masks);
            assignmap(material, DECAL, skin.decal);
            if(skin.decal && (skin.decal->type & Texture::ALPHA)) material.info[1] |= DECAL_ALPHA;
            if(skin.cutoff > 0)
            {
                assignmap(material, COVERAGE, skin.diffuse);
                if(material.maps[COVERAGE]) material.colorcutoff.w = skin.cutoff;
            }
            material.colorcutoff = vec4(skin.color, material.colorcutoff.w);
            material.glow = vec4(skin.glow, skin.glowdelta, skin.fullbright, 0);
            material.pulse.w = skin.glowpulse;
            material.legacy = vec4(skin.gloss, skin.spec, 1, 1);
            material.uvs.w = skin.scroll.x;
            material.uvt.w = skin.scroll.y;
        }

        static bool materialsupported()
        {
            if(!supported() || !glUniform2ui_ || !glGetIntegeri_v_ || !glGetInteger64i_v_) return false;
            if(!checkedlimits)
            {
                GLint bindings = 0, blocks = 0, units = 0;
                glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
                glGetIntegerv(GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS, &units);
                if(bindings >= MATERIAL_BINDING_COUNT && blocks >= BUFFER_COUNT + 1 && units >= MATERIAL_TEXTURE_UNITS)
                    glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &materiallimit);
                checkedlimits = true;
            }
            return materiallimit > 0;
        }

        void setsurfacematerials(const std::vector<MaterialSource> &sources)
        {
            surfaces = sources;
        }

        void releasematerials()
        {
            if(buffer) glDeleteBuffers_(1, &buffer);
            buffer = 0;
            std::vector<MaterialSource>().swap(surfaces);
            std::vector<Material>().swap(uploaded);
            std::vector<Material>().swap(records);
            std::vector<MaterialBatch>().swap(batches);
            materiallimit = 0;
            checkedlimits = false;
        }

        static void resolvebatch(Material &material, uint index, uint texturemask)
        {
            MaterialBatch *batch = &batches.back();
            uint count = batch->count, units[TEXTURE_ROLES] = {};
            for(uint i = 0; i < TEXTURE_ROLES; ++i)
            {
                GLuint texture = (texturemask & (1u << i)) ? material.maps[i] : 0;
                if(!texture) continue;
                GLuint *slot = std::find(batch->textures, batch->textures + count, texture);
                if(slot == batch->textures + count)
                {
                    if(count == MATERIAL_TEXTURE_UNITS)
                    {
                        batch->end = index;
                        batches.push_back({ index, index, 0, {} });
                        resolvebatch(material, index, texturemask);
                        return;
                    }
                    *slot = texture;
                    ++count;
                }
                units[i] = uint(slot - batch->textures) + 1;
            }
            batch->count = count;
            batch->end = index + 1;
            memcpy(material.maps, units, sizeof(units));
        }

        unsigned int preparematerials(MaterialTextures textures)
        {
            if(!prepare() || surfaces.empty() || !materialsupported() || surfaces.size() > size_t(materiallimit)/sizeof(Material)) return 0;
            const uint texturemask = textures == REFLECTION_MATERIAL_TEXTURES
                ? (1u << DIFFUSE) | (1u << GLOW) | (1u << COVERAGE) | (1u << DETAIL_DIFFUSE) | (1u << DECAL) : (1u << TEXTURE_ROLES) - 1;
            records.clear();
            records.reserve(surfaces.size());
            batches.clear();
            batches.push_back({ 0, 0, 0, {} });
            for(uint i = 0; i < surfaces.size(); ++i)
            {
                const MaterialSource &source = surfaces[i];
                records.emplace_back();
                Material &material = records.back();
                material.info[0] = source.mesh < 0 ? source.surface : 0x80000000u | i;
                if(source.mesh < 0) worldmaterial(source.surface, material);
                else modelmaterial(source, material);
                resolvebatch(material, i, texturemask);
            }

            const size_t size = records.size()*sizeof(Material);
            if(buffer && records.size() == uploaded.size() && !memcmp(records.data(), uploaded.data(), size)) return uint(batches.size());
            GLint previous = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
            {
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
            if(!buffer) glGenBuffers_(1, &buffer);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(size), records.data(), GL_DYNAMIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
            if(!buffer || glGetError() != GL_NO_ERROR)
            {
                uploaded.clear();
                return 0;
            }
            uploaded.swap(records);
            return uint(batches.size());
        }

        void bindmaterialbatch(unsigned int program, unsigned int batch)
        {
            ASSERT(batch < batches.size());
            const MaterialBatch &entry = batches[batch];
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING, buffer);
            glUniform2ui_(glGetUniformLocation_(program, "rtMaterialRange"), entry.first, entry.end);
            glUniform1f_(glGetUniformLocation_(program, "rtTime"), float(lastmillis));
            glUniform2f_(glGetUniformLocation_(program, "rtLegacyScale"), pbrroughnessscale, pbrspecularscale);
            GLint active = GL_TEXTURE0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            for(uint i = 0; i < entry.count; ++i)
            {
                glActiveTexture_(GL_TEXTURE0 + i);
                if(glBindSampler_) glBindSampler_(i, 0);
                glBindTexture(GL_TEXTURE_2D, entry.textures[i]);
            }
            glActiveTexture_(GLenum(active));
        }

        unsigned long long materialbytes()
        {
            return uploaded.size()*sizeof(Material);
        }
    }
}
