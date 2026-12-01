#ifndef SAUERRACT_PARTICLERENDERER_H
#define SAUERRACT_PARTICLERENDERER_H

// Shared particle rendering types. Include after engine.h.
struct particleemitter;

enum
{
    PT_PART = 0,
    PT_TAPE,
    PT_TRAIL,
    PT_TEXT,
    PT_TEXTUP,
    PT_METER,
    PT_METERVS,
    PT_FIREBALL,
    PT_LIGHTNING,
    PT_FLARE,

    PT_MOD       = 1<<8,
    PT_RND4      = 1<<9,
    PT_LERP      = 1<<10, // use very sparingly - order of blending issues
    PT_TRACK     = 1<<11,
    PT_BRIGHT    = 1<<12,
    PT_SOFT      = 1<<13,
    PT_HFLIP     = 1<<14,
    PT_VFLIP     = 1<<15,
    PT_ROT       = 1<<16,
    PT_CULL      = 1<<17,
    PT_FEW       = 1<<18,
    PT_ICON      = 1<<19,
    PT_NOTEX     = 1<<20,
    PT_SHADER    = 1<<21,
    PT_NOLAYER   = 1<<22,
    PT_COLLIDE   = 1<<23,
    PT_HAZE      = 1<<24,
    PT_SCROLL    = 1<<25,
    PT_FADE      = 1<<26,
    PT_FLIP      = PT_HFLIP | PT_VFLIP | PT_ROT
};

struct particle
{
    vec o, d;
    int gravity, fade, millis;
    bvec color;
    uchar flags;
    float size;
    union
    {
        const char *text;
        float val;
        physent *owner;
        struct
        {
            uchar color2[3];
            uchar progress;
        };
    };
};

struct partvert
{
    vec pos;
    bvec4 color;
    vec2 tc;
};

struct partrenderer
{
    Texture *tex;
    const char *texname;
    int texclamp;
    uint type;
    int stain;
    float softblenddistance = 0;
    string info;

    partrenderer(const char *texname, int texclamp, int type, int stain = -1);
    partrenderer(int type, int stain = -1);
    virtual ~partrenderer();

    virtual void init(int n) {}
    virtual void reset() = 0;
    virtual void resettracked(physent *owner) {}
    virtual particle *addpart(const vec &o, const vec &d, int fade, int color, float size, int gravity = 0) = 0;
    virtual void update() {}
    virtual void render() = 0;
    virtual bool haswork() = 0;
    virtual int count() = 0;
    virtual void cleanup() {}
    virtual void seedemitter(particleemitter &pe, const vec &o, const vec &d, int fade, float size, int gravity) {}
    virtual void preload();

    void calc(particle *p, int &blend, int &ts, vec &o, vec &d, bool step = true);
    void debuginfo();
};

struct quadparticlerenderer : partrenderer
{
    partvert *verts;
    particle *parts;
    int maxparts, numparts, lastupdate;
    GLuint vbo;

    quadparticlerenderer(const char *texname, int type, int stain = -1);
    void cleanup() override;
    void init(int n) override;
    void reset() override;
    int count() override;
    void render() override;

protected:
    virtual void genverts() = 0;
    void genvbo();
};

void particlequad(const vec &o, float size, partvert *verts);
void particletape(const vec &o, const vec &end, float size, partvert *verts);
void rotatedparticlequad(const vec &o, float size, partvert *verts, int rotation);

#endif
