#ifndef SAUERRACT_LIGHTING_H
#define SAUERRACT_LIGHTING_H

#include <stdint.h>

struct vec;
struct extentity;
struct lightshape;
struct Shader;
struct matrix4;

namespace renderer
{
    namespace lighting
    {
        struct GPULight;
        constexpr unsigned int SKY_LIGHT_ID = 2;
        constexpr int LEGACY_SKY_UNIT = 29, RADIANCE_HINT_UNIT = 30, RADIANCE_HINT_TEXTURES = 4;
        constexpr int OPAQUE_COMPOSITE_TEXTURES = 3 + RADIANCE_HINT_TEXTURES; // Reflections, AO and legacy sky visibility.
        // Borrowed G-buffer inputs. The renderer binds the shared HDR target and viewport.
        struct OpaqueInputs
        {
            unsigned int color, normal, depth, shadowoffset;
            bool depthattached, packedstencil;
        };

        enum SampleMode { SINGLE, RESOLVE, MASKED_SAMPLES, PER_SAMPLE, RESOLVE_MASKED_SIGNALS, RESOLVE_PER_SAMPLE_SIGNALS };
        enum SignalCapture { NO_CAPTURE, DEBUG_CAPTURE, TEMPORAL_CAPTURE, REDUCED_COMPOSE, CAPTURE_COUNT };
        enum TemporalSignal { TEMPORAL_DIRECT = 1, TEMPORAL_SKY = 2, TEMPORAL_ALL = TEMPORAL_DIRECT | TEMPORAL_SKY };
        struct TemporalOutput
        {
            unsigned int direct = 0, sky = 0, geometry = 0;
            // Moments are ordered direct, sky. Variance packs the enabled signals in that order.
            unsigned int moments[2] = {}, variance = 0;
        };

        struct SpatialOutput
        {
            unsigned int radiance[2] = {}, variance[2] = {};
            int signals = 0, inputstatistics = 0;
        };

        struct LightingStatistics
        {
            int moments = 0, variance = 0;
        };

        struct SpatialBuffers
        {
            unsigned int radiance[2] = {}, variance[2] = {}, fbo[2] = {};
            bool failed = false;

            void cleanup();
            bool setup(int width, int height, bool varianceguided = true);
        };

        void setdenoisegeometry(int width, int height, const matrix4 &projection, bool gi = false);

        struct DirectLayout
        {
            SampleMode mode;
            int depthformat;
            bool packednormal;
            SignalCapture capture = NO_CAPTURE;
            bool bluenoise = false;
            int indirect = 0; // 1 uses baked world lighting, 2 adds an exact per-sample probe signal.
            bool rasterparity = false;

            int traceshaderpass() const
            {
                return capture == REDUCED_COMPOSE ? 9 : capture == TEMPORAL_CAPTURE ? 8 : capture == DEBUG_CAPTURE ? 0 : 6;
            }

            int capturesamples(int samples) const
            {
                return capture == TEMPORAL_CAPTURE && mode == RESOLVE ? 0 : samples;
            }

            bool operator==(const DirectLayout &other) const
            {
                return mode == other.mode && depthformat == other.depthformat && packednormal == other.packednormal &&
                       capture == other.capture && bluenoise == other.bluenoise && indirect == other.indirect && rasterparity == other.rasterparity;
            }
        };

        struct VisibilityShader
        {
            Shader *shader = nullptr;
            int coverage = -1, mode = 0, sundebug = 0, localdebug = 0;
            bool statistics = false, skydebug = false, pending = false;
            int skyunit = 5;
        };

        Shader *loaddirectshader(const DirectLayout &layout);
        Shader *loadsamplingdebugshader(const DirectLayout &layout);
        Shader *loadsignalcompositor(const DirectLayout &layout, int debug);
        Shader *loadreducedcompositor(DirectLayout layout, bool hmmreceiver, const VisibilityShader &visibility);
        Shader *loadtemporalshader(const DirectLayout &layout, bool debug, bool moments);
        Shader *loadtemporaldebugshader();
        Shader *loadvarianceshader(const DirectLayout &layout, bool prepared = false);
        Shader *loadvariancedebugshader();
        VisibilityShader preparevisibilityshader(const DirectLayout &layout, bool hmmreceiver, bool diagnostics, bool skydebug = false);
        bool setupsignals(int samples, bool split, int compactmask, bool fused);
        void cleanupsignals();
        int setupscaledlighting(int samples, int demand);
        void preloadsignaldebugshaders(int samples, int scaled);
        int scaleddiagnosticrequests();
        int compactlightingmask(int scaled, int reconstruction);
        const char *lightingresolutionprofile();
        int temporalrequests();
        int spatialrequests();
        void preloadfiltershaders(int samples);
        Shader *loadspatialshader(const DirectLayout &layout, bool prepared = false);
        Shader *loadspatialdebugshader();
        void beginlightinghistoryframe(int checkerboard);
        void drawcheckerboard(Shader &program, int index, int width, int height, int samples, const Shader *visibility,
                              bool offsetreceiver, uint frame, int debug = 0);
        void finishcheckerboard(int index, uint frame);
        void capturetemporalview();
        extern int lightingtemporalvalidation, lightingtemporaldebug, lightingtemporalsignal;
        extern int lightingtemporalreason, lightingvariance, lightingvariancedebug;
        extern int lightingspatialdebug, lightingspatialsignal;
        void snapshottemporallights();
        void collecttemporallights(const GPULight *statics, int staticcount, const GPULight *dynamics, int dynamiccount);
        float temporalskyframes();
        unsigned int temporalskyoccluders();
        void invalidatelightinghistory(int signals = TEMPORAL_ALL);
        void invalidatelegacyhistory(int signals = TEMPORAL_ALL);
        void cleanuptemporal();
        void retainnativehistory(int signals);
        void cleanupscaledhistory(int stream);
        TemporalOutput reconstructlighting(Shader &program, Shader *variance, Shader *spatial, int samples, int signals,
                                           const Shader *visibility, bool offsetreceiver, LightingStatistics statistics, SpatialOutput &filtered,
                                           int w = 0, int h = 0, int stream = 0);
        bool shadedirect(const OpaqueInputs &inputs, Shader &shader, const DirectLayout &layout, int samplecount,
                         const VisibilityShader &visibilityshader, Shader *compositor = nullptr, bool skydebug = false, bool diagnostic = false,
                         Shader *temporal = nullptr, int temporalsignals = 0, Shader *variance = nullptr, bool variancedebug = false,
                         Shader *spatial = nullptr, Shader *spatialdebug = nullptr, int scaled = 0, Shader *scaledtemporal = nullptr,
                         Shader *reducedcompose = nullptr, LightingStatistics statistics = {});
        extern int lightingsamplingdebug;
        unsigned int samplingtexture();
        struct SamplingBindings
        {
            SamplingBindings(unsigned int noise, int textureunit);
            ~SamplingBindings();
            void bind(int temporalsignals, int frame) const;
            SamplingBindings(const SamplingBindings &) = delete;
            SamplingBindings &operator=(const SamplingBindings &) = delete;

        private:
            int unit, texture = 0, sampler = 0;
        };
        void updatevisibility(bool enabled);
        bool visibilitydiagnosticsrequested();
        void cleanupvisibility();
        extern int lightingskydebug;
        bool skydebugvisibilityrequested();
        bool skytracedebug();
        Shader *loadskydebugshader(const DirectLayout &layout);
        void cleanupsky();
        bool updatesky(bool sunactive, GPULight &light);
        unsigned int skytexture();
        bool physicalskysourceactive();
        bool bakeskyactive();
        float gibakeskyintensity();
        unsigned int skyatmosphererevision();
        unsigned int skysourcerevision();

        struct SkyBindings
        {
            explicit SkyBindings(bool enabled, int textureunit, bool diagnostics);
            ~SkyBindings();
            void bind(bool giimportance = false, bool bake = false, bool bakeintensity = false) const;
            SkyBindings(const SkyBindings &) = delete;
            SkyBindings &operator=(const SkyBindings &) = delete;

        private:
            int unit, texture = 0, sampler = 0, buffer = 0, generic = 0;
            int64_t offset = 0, size = 0;
            int atmospheretexture = 0, atmospheresampler = 0;
            bool seamless = false;
        };

        struct VisibilityBindings
        {
            Shader *shader = nullptr;
            int mode = 0, sundebug = 0, localdebug = 0;
            explicit VisibilityBindings(const VisibilityShader &selection);
            ~VisibilityBindings();
            void bind(const Shader &program) const;
            VisibilityBindings(const VisibilityBindings &) = delete;
            VisibilityBindings &operator=(const VisibilityBindings &) = delete;

        private:
            struct Binding
            {
                int name;
                int64_t offset, size;
            };
            static constexpr int coverageunits = 16;
            Binding buffers[4];
            int textures[coverageunits], samplers[coverageunits], activeunit;
            int generic, coveragecount = 0;
            bool statistics = false;
        };

        enum LightType : uint32_t { SUN, POINT, SPOT, SPHERE, DISK, RECTANGLE, SKY, CAPSULE, LIGHT_TYPE_COUNT };
        enum LightFlags : uint32_t
        {
            ENABLED = 1u << 0, DYNAMIC = 1u << 1, SHADOW = 1u << 2, DYNAMIC_SHADOW = 1u << 3,
            VOLUMETRIC = 1u << 4, SPECULAR = 1u << 5, COLORED_SHADOW = 1u << 6, CONE = 1u << 7,
            SECONDARY = 1u << 8, VISIBLE = 1u << 9, HAS_SECONDARY = 1u << 10, DELTA = 1u << 11,
            POINT_RT = 1u << 12, SPOT_RT = 1u << 13, AREA_RT = 1u << 14, TWO_SIDED = 1u << 15, UNBOUNDED = 1u << 16
        };

        // std430 ABI shared with config/glsl/lighting/lights.cfg.
        struct alignas(16) GPULight
        {
            float positionRange[4];   // World position and influence radius.
            float directionOuter[4];  // Sun/spot axis and cone cosine, or planar normal and enclosing radius.
            float colorIntensity[4];  // Normalized authored RGB and transport intensity.
            float shapeInner[4];      // Dimensions, inverse local range squared, inner cone cosine or inverse planar area.
            float orientation[4];     // Local-to-world emitter quaternion (x, y, z, w).
            uint32_t metadata[4];     // Stable ID, type, flags, and authored intensity bits (environment revision for sky).
            float localAttenuation[4]; // Authored exponent, normalized core, edge and enable flag.
        };

        enum { STATIC_LIGHT_BINDING = 0, DYNAMIC_LIGHT_BINDING = 1, LOCAL_LIGHT_GRID_BINDING = 2, LOCAL_LIGHT_TILE_SIZE = 64 };
        struct LocalLightBounds
        {
            int x1, y1, x2, y2, slot;
            uint32_t flags;
        };

        enum DirectDemand { DIRECT_DELTA = 1, DIRECT_DIFFUSE = 2, DIRECT_SPECULAR = 4 };
        struct LightStorage
        {
            unsigned int staticbuffer, dynamicbuffer, environment, localgrid;
            int staticcount, dynamiccount, sunslot, gridwidth;
            bool sunactive, pointactive, spotactive, areaactive;
            int sampletiles, previoussampletiles, samplemap, localgridbase;
            int directdemand, refinedgridbase;
        };

        extern int raytracedlighting, lightingsundebug, lightingpoint, lightingpointdebug;
        extern int lightingspot, lightingspotdebug;
        extern int lightingarea, lightingareadebug;
        bool maparea(const extentity &light);
        void setareashape(GPULight &light, const lightshape &shape);
        GPULight makelight(uint32_t id, LightType type, uint32_t flags, const vec &color, float intensity);
        GPULight makemaplight(const extentity &e, uint32_t id, const vec &position, float intensity, bool moving);
        bool mapsun(GPULight &sun);
        extern float lightingsunangularradius;
        bool mappoint(const extentity &light);
        float pointemissionradius(const extentity &light);
        bool mapspot(const extentity &light);
        float spotemissionradius(const extentity &light);
        void setspotcone(GPULight &light, const vec &axis, int degrees);
        void tightenspotbounds(const GPULight &light, vec &center, float &range);
        void collectlocalbounds(const GPULight *statics, const GPULight *dynamics, LightStorage &storage);
        bool buildlocalgrid(LightStorage &storage, uint32_t sunflags, int samplewidth, int sampleheight, bool checkerboard);
        void preloadlocaldepthshader(bool multisample);
        bool refinelocalgrid(const LightStorage &storage, int samples);
        const LocalLightBounds *localreceiverbounds(int &count);
        const GPULight &storedlight(int slot);
        void releaselocalgrid();
        LightStorage lightstorage();
        void lightstoragerevisions(unsigned int &statics, unsigned int &dynamics);
        bool lightstoragesupported();
        bool bakelightstoragesupported();
        int collectlightstorage(bool direct);
        bool synclightstorage(int samplewidth, int sampleheight, bool checkerboard, bool direct);
        bool directcapturesize(int &width, int &height);
        void releaselightstorage(bool releasebakeresources);
        void clearmaplights();
        void maplightschanged();
        void maplightchanged(int entity, bool identitychanged = false);
        void mapspotchanged(extentity *light);
        void collectdynamiclights();
        void resetdynamiclightcollection();
        void adddynamiclight(uint32_t id, const vec &position, float range, const vec &color,
                             const vec &direction, int spot, int flags);

        void maploaded();
        void mapunloaded();
        bool preparationneeded();
        void prepareview(int samples, bool preserve, bool hmmreceiver);
        void beginview(int samples, bool preserve, bool hmmreceiver, bool loading = false);
        bool physical();
        void updatelights();
        void shadeopaque(const OpaqueInputs &inputs);
        void cleanup();
    }
}

#endif
