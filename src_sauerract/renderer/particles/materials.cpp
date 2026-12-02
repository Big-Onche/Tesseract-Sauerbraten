#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        bool detail::materialproperty(MaterialDefinition &entry, const std::string &key, const Arguments &args)
        {
            GPUMaterial &m = entry.gpu;
            if(key == "texture" || key == "thicknessmap" || key == "normalmap" || key == "distortiontexture")
            {
                if(args.size() != 1 || args[0].empty() || args[0].find_first_of("\r\n\t\f") != std::string::npos) return false;
                if(key == "texture") copystring(entry.texture, args[0].c_str());
                if(key == "thicknessmap") { copystring(entry.thicknessmap, args[0].c_str()); m.maps |= 1; }
                if(key == "normalmap") { copystring(entry.normalmap, args[0].c_str()); m.maps |= 2; }
                if(key == "distortiontexture") { copystring(entry.distortiontexture, args[0].c_str()); m.maps |= 4; }
                return true;
            }
            if(key == "lighting") return namedvalue(args, m.lighting, { "unlit", "emissive", "diffuse", "scattering" });
            if(key == "lightingquality") return args.size() == 1 && integer(args[0], m.lightquality, 0, 3);
            if(key == "density") return numbers(args, &m.density, 1, 0, 100);
            if(key == "absorption") return numbers(args, &m.absorption, 1, 0, 100);
            if(key == "scattering") return numbers(args, &m.scattering, 1, 0, 100);
            if(key == "anisotropy") return numbers(args, &m.anisotropy, 1, -0.95f, 0.95f);
            if(key == "opticalthickness") return numbers(args, &m.thickness, 1, 0, 100);
            if(key == "scatteringcolor") return numbers(args, m.scatteringcolor, 3, 0, 1);
            if(key == "emission") return numbers(args, m.emission, 3, 0, 100);
            if(key == "ambientinfluence") return numbers(args, &m.ambientinfluence, 1, 0, 10);
            if(key == "directlightinfluence") return numbers(args, &m.directinfluence, 1, 0, 10);
            if(key == "shadowdensity") return numbers(args, &m.shadowdensity, 1, 0, 10);
            if(key == "deformation") return args.size() == 1 && integer(args[0], m.deformation, 0, 1);
            if(key == "deformationmode") return namedvalue(args, m.deformationmode, { "generic", "flame", "smoke" });
            if(key == "deformationstrength") return numbers(args, &m.deformationprimary[0], 1, 0, 1);
            if(key == "deformationscale") return numbers(args, &m.deformationprimary[1], 1, 0.01f, 64);
            if(key == "deformationspeed") return numbers(args, &m.deformationprimary[2], 1, 0, 32);
            if(key == "deformationdirection") return numbers(args, m.deformationdirection, 2, -1, 1);
            if(key == "deformationsecondary") return numbers(args, &m.deformationsecondary[0], 1, 0, 1);
            if(key == "deformationsecondaryscale") return numbers(args, &m.deformationsecondary[1], 1, 0.01f, 64);
            if(key == "deformationsecondaryspeed") return numbers(args, &m.deformationsecondary[2], 1, 0, 32);
            if(key == "deformationsecondarydirection") return numbers(args, m.deformationsecondarydirection, 2, -1, 1);
            if(key == "deformationheightpower") return numbers(args, &m.deformationheightpower, 1, 0.01f, 16);
            if(key == "densitynoise") return numbers(args, &m.densitynoise, 1, 0, 1);
            if(key == "erosion") return args.size() == 1 && integer(args[0], m.erosion, 0, 1);
            if(key == "erosionsoftness") return numbers(args, &m.erosionsoftness, 1, 0.01f, 1);
            if(key == "emissivevariation") return numbers(args, &m.emissivevariation, 1, 0, 1);
            if(key == "distortion") return args.size() == 1 && integer(args[0], m.distortion, 0, 1);
            if(key == "distortiononly") return args.size() == 1 && integer(args[0], m.distortiononly, 0, 1);
            if(key == "distortionmode") return namedvalue(args, m.distortionmode, { "none", "heat", "normal", "radial", "generic" });
            if(key == "distortionstrength") return numbers(args, &m.distortionstrength, 1, 0, 128);
            if(key == "distortionscale") return numbers(args, &m.distortionscale, 1, 0.01f, 64);
            if(key == "distortionspeed") return numbers(args, &m.distortionspeed, 1, 0, 32);
            if(key == "distortiondirection") return numbers(args, m.distortiondirection, 2, -1, 1);
            if(key == "distortionsecondary") return numbers(args, &m.distortionsecondary, 1, 0, 1);
            if(key == "distortionsecondaryscale") return numbers(args, &m.distortionsecondaryscale, 1, 0.01f, 64);
            if(key == "distortionsecondaryspeed") return numbers(args, &m.distortionsecondaryspeed, 1, 0, 32);
            if(key == "distortionfalloff") return numbers(args, &m.distortionfalloff, 1, 0.01f, 16);
            if(key == "refractionior") return numbers(args, &m.refractionior, 1, 1, 4);
            if(key == "refractionthickness") return numbers(args, &m.refractionthickness, 1, 0, 16);
            if(key == "distortioninnerradius") return numbers(args, &m.distortioninner, 1, 0, 1);
            if(key == "distortionouterradius") return numbers(args, &m.distortionouter, 1, 0, 1);
            if(key == "distortionringwidth") return numbers(args, &m.distortionringwidth, 1, 0.001f, 1);
            if(key == "distortionirregularity") return numbers(args, &m.distortionirregularity, 1, 0, 0.5f);
            const char *opticalflags[] = { "selfattenuation", "selfshadow", "castshadow", "receiveshadow" };
            loopi(4) if(key == opticalflags[i])
            {
                uint32_t enabled;
                if(args.size() != 1 || !integer(args[0], enabled, 0, 1)) return false;
                m.opticalflags = (m.opticalflags & ~(1u << i)) | (enabled << i);
                return true;
            }
            if(key == "blend") return namedvalue(args, m.blend, { "alpha", "additive", "multiply" });
            if(key == "billboard") return namedvalue(args, m.billboard, { "camera", "velocity", "directional", "stretched", "segment", "trail" });
            if(key == "color") return numbers(args, m.color, 3, 0, 100);
            if(key == "opacity") return numbers(args, &m.opacity, 1, 0, 1);
            if(key == "emissive") return numbers(args, &m.emissive, 1, 0, 100);
            if(key == "softparticle")
            {
                uint32_t enabled;
                if(args.size() != 1 || !integer(args[0], enabled, 0, 1)) return false;
                m.padding[0] = float(enabled);
                return true;
            }
            if(key == "softdistance") return numbers(args, &m.softdistance, 1, 0.001f, 10000);
            if(key == "stretch") return numbers(args, &m.stretch, 1, 0, 100);
            if(key == "spritesheet") return args.size() == 2 && integer(args[0], m.columns, 1, 64) && integer(args[1], m.rows, 1, 64);
            if(key == "animationrate") return numbers(args, &m.animationrate, 1, 0, 1000);
            if(key == "alphacutoff") return numbers(args, &m.alphacutoff, 1, 0, 1);
            if(key == "legacybrightness")
            {
                uint32_t enabled;
                if(args.size() != 1 || !integer(args[0], enabled, 0, 1)) return false;
                m.legacybrightness = float(enabled);
                return true;
            }
            return false;
        }

        void detail::releasetextures(Definitions &registry)
        {
            for(MaterialDefinition &entry : registry.materials)
            {
                releaseparticletexture(entry.tex);
                releaseparticletexture(entry.thicknesstex);
                releaseparticletexture(entry.normaltex);
                releaseparticletexture(entry.distortiontex);
                entry.tex = entry.thicknesstex = entry.normaltex = entry.distortiontex = NULL;
            }
        }

        bool detail::retaintextures(Definitions &candidate)
        {
            for(MaterialDefinition &entry : candidate.materials) entry.tex = entry.thicknesstex = entry.normaltex = entry.distortiontex = NULL;
            GLint binding = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
            bool success = true;
            for(MaterialDefinition &entry : candidate.materials)
            {
                if(!entry.name[0]) continue;
                entry.tex = retainparticletexture(entry.texture);
                if(entry.thicknessmap[0]) entry.thicknesstex = retainparticletexture(entry.thicknessmap);
                if(entry.normalmap[0]) entry.normaltex = retainparticletexture(entry.normalmap);
                if(entry.distortiontexture[0]) entry.distortiontex = retainparticletexture(entry.distortiontexture);
                const char *missing = !entry.tex ? entry.texture : entry.thicknessmap[0] && !entry.thicknesstex ? entry.thicknessmap :
                    entry.normalmap[0] && !entry.normaltex ? entry.normalmap : entry.distortiontexture[0] && !entry.distortiontex ?
                    entry.distortiontexture : NULL;
                if(missing)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Material '%s' could not load texture '%s'", entry.name, missing);
                    success = false;
                    break;
                }
            }
            glBindTexture(GL_TEXTURE_2D, GLuint(binding));
            if(!success) releasetextures(candidate);
            return success;
        }

        int detail::batchmaterial(int batch, const Definitions &definitions)
        {
            if(batch >= LEGACY_BATCHES) return batch - LEGACY_BATCHES;
            if(batch > PART_LENS_FLARE || definitions.legacy[batch] < 0) return -1;
            return definitions.emitters[definitions.legacy[batch]].material;
        }

        int detail::visiblebatchmaterial(int batch, const Definitions &definitions)
        {
            if(!drawable(batch)) return -1;
            const int material = batchmaterial(batch, definitions);
            return material >= 0 && !definitions.materials[material].gpu.distortiononly ? material : -1;
        }

        void detail::listmaterials()
        {
            const Definitions &definitions = currentdefinitions();
            loopi(MAX_MATERIALS) if(definitions.materials[i].name[0])
                conoutf(CON_INIT, "%d  %s  %s", i, definitions.materials[i].name, definitions.materials[i].texture);
        }
    }
}
