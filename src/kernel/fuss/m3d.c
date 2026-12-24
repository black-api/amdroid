/* m3d.c - a real 3D mesh subsystem for Fuss programs.
 *
 * Unlike r3d.c (a grid raycaster), this projects actual boxes, wedges and
 * triangles with a perspective camera (position, yaw, pitch, FOV), a depth
 * buffer, back-face culling, Lambert sun lighting, up to four coloured point
 * lights per frame and distance fog, into a private picture that is then
 * stretched to the window (m3d_present). The game logic lives in Fuss; this
 * only draws. Coordinates: x east, y up, z south, metres. Yaw 0 looks along
 * -z; positive yaw turns right, positive pitch looks up. Angles are radians.
 *
 * Per frame a program calls: m3d_sky(colour), m3d_cam(...), m3d_light(...),
 * any m3d_plight(...), then m3d_box / m3d_box3 / m3d_wedge / m3d_boxv for
 * everything it wants drawn, m3d_rect for overlays (a scope mask), and
 * m3d_present(x, y, w, h). m3d_cam clears the picture to the sky colour.
 *
 * Pattern modes (the last argument of the shape calls): 0 flat colour,
 * 1 ceramic tiles, 2 brick, 3 metal panels, 4 big checker, 5 speckle.
 * m3d_boxv draws in camera space (x right, y up, z in front of the eye):
 * that is for the weapon held in front of the camera.
 */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/fb.h"
#include "amdroid/font.h"
#include "amdroid/kmath.h"
#include "amdroid/fat32.h"
#include <string.h>

#define MAXPL 4
#define NEAR  0.08
#define PI    3.141592653589793

typedef struct { double x, y, z, r, g, b, rad; } PLight;

static u32 *buf;
static float *zb;              /* 1/depth per pixel, bigger is nearer */
static int bw, bh;
static void *owner;
static int owned;

static double camx, camy, camz;
static double fw[3], rt[3], up2[3];
static double focal;
static u32 skycol = 0x87B5E5;
static double amb = 0.45, fogd = 0.012;
static double sunv[3] = { 0.4, 0.8, 0.3 };   /* direction TO the sun, unit */
static PLight pls[MAXPL];
static int npl;

static void release_all(void){
    if(buf) kfree(buf);
    if(zb) kfree(zb);
    buf = 0; zb = 0; bw = bh = 0; npl = 0;
}
void m3d_release(void *o){
    if(owned && owner == o){ release_all(); owned = 0; }
}
static void claim(void){
    void *cur = (void *)fz_task_cur;
    if(owned && owner != cur) release_all();
    owner = cur; owned = 1;
}
static void need_buf(const char *who){ if(!buf) fz_die("%s: call m3d_init() first", who); }

static double d3(double x){ return x; }
static void norm3(double v[3]){
    double l = ksqrt(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if(l < 1e-9){ v[0] = 0; v[1] = 1; v[2] = 0; return; }
    v[0] /= l; v[1] /= l; v[2] /= l;
}
static double dot3(const double a[3], const double b[3]){ return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; }

/* ---------- a vertex on its way to the screen ---------- */
typedef struct {
    double vx, vy, vd;         /* view space: right, up, forward depth */
    double u, v;               /* pattern coordinates, metres */
    double lr, lg, lb;         /* lighting multipliers, 256 = 1.0 */
} Vtx;

/* Lambert sun + ambient + point lights, at a world point with a unit normal.
 * Colours come back as 0..512 multipliers (256 = unlit). */
static void light_at(const double p[3], const double n[3], double *lr, double *lg, double *lb){
    double sd = dot3(n, sunv);
    if(sd < 0) sd = 0;
    double r = amb * 256.0 + sd * 200.0, g = r, b = r;
    for(int i = 0; i < npl; i++){
        double lx = pls[i].x - p[0], ly = pls[i].y - p[1], lz = pls[i].z - p[2];
        double d = ksqrt(lx*lx + ly*ly + lz*lz);
        if(d < 1e-4 || d >= pls[i].rad) continue;
        double nd = (n[0]*lx + n[1]*ly + n[2]*lz) / d;
        if(nd <= 0) continue;
        double att = 1.0 - d / pls[i].rad;
        att *= att;
        double k = nd * att * 256.0;
        r += pls[i].r * k / 255.0;
        g += pls[i].g * k / 255.0;
        b += pls[i].b * k / 255.0;
    }
    *lr = r; *lg = g; *lb = b;
}

static int hash2(int x, int y){
    unsigned h = (unsigned)(x * 374761393 + y * 668265263);
    h = (h ^ (h >> 13)) * 1274126177u;
    return (int)((h ^ (h >> 16)) % 1000);
}
static double fracd(double x){
    double f = kfloor(x);
    return x - f;
}
/* How much of the base colour survives the pattern at (u, v): 256 = all. */
static int pattern(int mode, double u, double v){
    if(mode <= 0) return 256;
    if(mode == 1){                                   /* ceramic tiles, 1 m */
        double fu = fracd(u), fv = fracd(v);
        if(fu < 0.055 || fv < 0.055) return 150;
        int c = (int)kfloor(u) + (int)kfloor(v);
        return (c & 1) ? 238 : 256;
    }
    if(mode == 2){                                   /* brick */
        double vv = v * 2.0;
        int row = (int)kfloor(vv);
        double fu = fracd(u + (row & 1 ? 0.5 : 0.0));
        if(fracd(vv) < 0.14 || fu < 0.045) return 160;
        return 215 + hash2((int)kfloor(u + (row & 1 ? 0.5 : 0.0)), row) % 42;
    }
    if(mode == 3){                                   /* metal panels, 2 m */
        if(fracd(u * 0.5) < 0.025 || fracd(v * 0.5) < 0.025) return 175;
        return 225 + hash2((int)kfloor(u * 0.5), (int)kfloor(v * 0.5)) % 32;
    }
    if(mode == 4){                                   /* big checker, 1 m */
        int c = (int)kfloor(u) + (int)kfloor(v);
        return (c & 1) ? 105 : 256;
    }
    if(mode == 5){                                   /* speckle */
        return 195 + hash2((int)kfloor(u * 4.0), (int)kfloor(v * 4.0)) % 62;
    }
    return 256;
}

/* ---------- rasterising ---------- */
typedef struct {
    double sx, sy;             /* screen position */
    double iw;                 /* 1/view depth */
    double uw, vw;             /* u/iw, v/iw for perspective-correct pattern */
    double lr, lg, lb;         /* light multipliers times iw */
    double fogw;               /* fog attenuation (at the vertex) times iw */
} SVtx;

static void raster(const SVtx *a, const SVtx *b, const SVtx *c, int br, int bg, int bb, int mode){
    double area = (b->sx - a->sx) * (c->sy - a->sy) - (b->sy - a->sy) * (c->sx - a->sx);
    if(kfabs(area) < 1e-9) return;
    /* fog colour */
    int fr = (int)((skycol >> 16) & 255), fg = (int)((skycol >> 8) & 255), fb = (int)(skycol & 255);
    int x0 = (int)(a->sx < b->sx ? a->sx : b->sx); if((int)c->sx < x0) x0 = (int)c->sx;
    int y0 = (int)(a->sy < b->sy ? a->sy : b->sy); if((int)c->sy < y0) y0 = (int)c->sy;
    int x1 = (int)(a->sx > b->sx ? a->sx : b->sx); if((int)c->sx > x1) x1 = (int)c->sx;
    int y1 = (int)(a->sy > b->sy ? a->sy : b->sy); if((int)c->sy > y1) y1 = (int)c->sy;
    if(x0 < 0) x0 = 0; if(y0 < 0) y0 = 0;
    if(x1 >= bw) x1 = bw - 1; if(y1 >= bh) y1 = bh - 1;
    double inva = 1.0 / area;
    for(int y = y0; y <= y1; y++){
        double py = y + 0.5;
        for(int x = x0; x <= x1; x++){
            double px = x + 0.5;
            double w0 = ((b->sx - px) * (c->sy - py) - (b->sy - py) * (c->sx - px)) * inva;
            double w1 = ((c->sx - px) * (a->sy - py) - (c->sy - py) * (a->sx - px)) * inva;
            double w2 = 1.0 - w0 - w1;
            if(w0 < 0 || w1 < 0 || w2 < 0) continue;
            double invz = w0 * a->iw + w1 * b->iw + w2 * c->iw;
            if(invz <= 0) continue;
            size_t idx = (size_t)y * (size_t)bw + (size_t)x;
            if(invz <= (double)zb[idx]) continue;
            double pf = 1.0;
            if(mode != 0){
                double u = (w0 * a->uw + w1 * b->uw + w2 * c->uw) / invz;
                double v = (w0 * a->vw + w1 * b->vw + w2 * c->vw) / invz;
                pf = pattern(mode, u, v) / 256.0;
            }
            double att = (w0 * a->fogw + w1 * b->fogw + w2 * c->fogw) / invz;
            if(att > 1.0) att = 1.0;
            if(att < 0.0) att = 0.0;
            double lr = (w0 * a->lr + w1 * b->lr + w2 * c->lr) / invz * pf;
            double lg = (w0 * a->lg + w1 * b->lg + w2 * c->lg) / invz * pf;
            double lb = (w0 * a->lb + w1 * b->lb + w2 * c->lb) / invz * pf;
            int r = (int)(br * lr / 256.0), g = (int)(bg * lg / 256.0), bl = (int)(bb * lb / 256.0);
            r = (int)(r * att + fr * (1.0 - att));
            g = (int)(g * att + fg * (1.0 - att));
            bl = (int)(bl * att + fb * (1.0 - att));
            if(r > 255) r = 255; if(g > 255) g = 255; if(bl > 255) bl = 255;
            if(r < 0) r = 0; if(g < 0) g = 0; if(bl < 0) bl = 0;
            zb[idx] = (float)invz;
            buf[idx] = ((u32)r << 16) | ((u32)g << 8) | (u32)bl;
        }
    }
}

static void to_screen(const Vtx *v, SVtx *s){
    double iw = 1.0 / v->vd;
    s->sx = bw * 0.5 + v->vx * focal * iw;
    s->sy = bh * 0.5 - v->vy * focal * iw;
    s->iw = iw;
    s->uw = v->u * iw; s->vw = v->v * iw;
    s->lr = v->lr * iw; s->lg = v->lg * iw; s->lb = v->lb * iw;
    s->fogw = iw / (1.0 + v->vd * v->vd * fogd);
}

/* Clip a view-space polygon against the near plane, then draw it as a fan. */
static void draw_poly(Vtx *p, int n, int br, int bg, int bb, int mode){
    Vtx clipped[10];
    int cn = 0;
    for(int i = 0; i < n; i++){
        Vtx *cur = &p[i], *prv = &p[(i + n - 1) % n];
        int cin = cur->vd >= NEAR, pin = prv->vd >= NEAR;
        if(cin != pin){
            double t = (NEAR - prv->vd) / (cur->vd - prv->vd);
            Vtx m;
            m.vx = prv->vx + (cur->vx - prv->vx) * t;
            m.vy = prv->vy + (cur->vy - prv->vy) * t;
            m.vd = NEAR;
            m.u = prv->u + (cur->u - prv->u) * t;
            m.v = prv->v + (cur->v - prv->v) * t;
            m.lr = prv->lr + (cur->lr - prv->lr) * t;
            m.lg = prv->lg + (cur->lg - prv->lg) * t;
            m.lb = prv->lb + (cur->lb - prv->lb) * t;
            if(cn < 10) clipped[cn++] = m;
        }
        if(cin && cn < 10) clipped[cn++] = *cur;
    }
    if(cn < 3) return;
    SVtx s[10];
    for(int i = 0; i < cn; i++) to_screen(&clipped[i], &s[i]);
    for(int i = 1; i + 1 < cn; i++) raster(&s[0], &s[i], &s[i + 1], br, bg, bb, mode);
}

/* A world-space vertex: unrotated local corner -> yaw/pitch -> world -> view. */
static void world_vtx(Vtx *out, double cx, double cy, double cz,
                      double lx, double ly, double lz, double yaw, double pitch,
                      const double nrm[3], const double wp[3], double u, double v){
    double cyw = kcos(yaw), syw = ksin(yaw), cp = kcos(pitch), sp = ksin(pitch);
    double y1 = ly * cp - lz * sp, z1 = ly * sp + lz * cp;
    double wx = cx + lx * cyw - z1 * syw;
    double wy = cy + y1;
    double wz = cz + lx * syw + z1 * cyw;
    double rx = wx - camx, ry = wy - camy, rz = wz - camz;
    out->vx = rx * rt[0] + ry * rt[1] + rz * rt[2];
    out->vy = rx * up2[0] + ry * up2[1] + rz * up2[2];
    out->vd = rx * fw[0] + ry * fw[1] + rz * fw[2];
    out->u = u; out->v = v;
    double lp[3] = { wx, wy, wz };
    double lr, lg, lb;
    light_at(nrm[0] ? lp : lp, nrm, &lr, &lg, &lb);
    (void)wp;
    out->lr = lr; out->lg = lg; out->lb = lb;
}

/* Rotate a local normal by yaw then pitch (the same turns as world_vtx). */
static void rot_nrm(double *nx, double *ny, double *nz, double yaw, double pitch){
    double cyw = kcos(yaw), syw = ksin(yaw), cp = kcos(pitch), sp = ksin(pitch);
    double y1 = *ny * cp - *nz * sp, z1 = *ny * sp + *nz * cp;
    double x1 = *nx;
    *nx = x1 * cyw - z1 * syw;
    *ny = y1;
    *nz = x1 * syw + z1 * cyw;
}

/* One face of a box: 4 local corners (counter-clockwise from outside),
 * uvChooser picks which local axes make u and v. */
static void box_face(double cx, double cy, double cz, double hx, double hy, double hz,
                     double yaw, double pitch, int br, int bg, int bb, int mode,
                     const double corners[4][3], double nx, double ny, double nz, int uvAxis){
    double n[3] = { nx, ny, nz };
    rot_nrm(&n[0], &n[1], &n[2], yaw, pitch);
    /* face centre, for back-face culling */
    double fc[3] = { 0, 0, 0 };
    for(int i = 0; i < 4; i++){ fc[0] += corners[i][0]; fc[1] += corners[i][1]; fc[2] += corners[i][2]; }
    fc[0] = fc[0] / 4; fc[1] = fc[1] / 4; fc[2] = fc[2] / 4;
    double cyw = kcos(yaw), syw = ksin(yaw), cp = kcos(pitch), sp = ksin(pitch);
    double y1 = fc[1] * cp - fc[2] * sp, z1 = fc[1] * sp + fc[2] * cp;
    double wcx = cx + fc[0] * cyw - z1 * syw, wcy = cy + y1, wcz = cz + fc[0] * syw + z1 * cyw;
    double tocam = (camx - wcx) * n[0] + (camy - wcy) * n[1] + (camz - wcz) * n[2];
    if(tocam <= 0) return;
    Vtx p[4];
    for(int i = 0; i < 4; i++){
        double u = uvAxis == 0 ? corners[i][0] : uvAxis == 1 ? corners[i][2] : corners[i][0];
        double v = uvAxis == 0 ? corners[i][1] : uvAxis == 1 ? corners[i][1] : corners[i][2];
        world_vtx(&p[i], cx, cy, cz, corners[i][0], corners[i][1], corners[i][2],
                  yaw, pitch, n, 0, u, v);
    }
    (void)hx; (void)hy; (void)hz;
    draw_poly(p, 4, br, bg, bb, mode);
}

static void draw_box(double cx, double cy, double cz, double sx, double sy, double sz,
                     double yaw, double pitch, u32 col, int mode, int viewspace){
    double hx = sx / 2, hy = sy / 2, hz = sz / 2;
    int br = (int)((col >> 16) & 255), bg = (int)((col >> 8) & 255), bb = (int)(col & 255);
    /* corners: 0(-,-,-) 1(+,-,-) 2(+,+,-) 3(-,+,-) 4(-,-,+) 5(+,-,+) 6(+,+,+) 7(-,+,+) */
    static const double C[8][3] = {
        {-1,-1,-1},{1,-1,-1},{1,1,-1},{-1,1,-1},{-1,-1,1},{1,-1,1},{1,1,1},{-1,1,1}
    };
    double loc[8][3];
    for(int i = 0; i < 8; i++){ loc[i][0] = C[i][0] * hx; loc[i][1] = C[i][1] * hy; loc[i][2] = C[i][2] * hz; }
    double ccx = cx, ccy = cy, ccz = cz;
    double syaw = yaw, spitch = pitch;
    if(viewspace){
        /* centre is in camera space; the box turns with the camera */
        ccx = camx + rt[0]*cx + up2[0]*cy + fw[0]*cz;
        ccy = camy + rt[1]*cx + up2[1]*cy + fw[1]*cz;
        ccz = camz + rt[2]*cx + up2[2]*cy + fw[2]*cz;
        /* local axes ride the camera basis: rotate the corner offsets in
         * view space, then map. Handled by rotating yaw/pitch into world
         * via a pre-transform of each corner below. */
        for(int i = 0; i < 8; i++){
            double lx = loc[i][0], ly = loc[i][1], lz = loc[i][2];
            double cp = kcos(pitch), sp = ksin(pitch), cyw = kcos(yaw), syw = ksin(yaw);
            double yy = ly * cp - lz * sp, zz = ly * sp + lz * cp;
            double xx = lx * cyw - zz * syw;
            zz = lx * syw + zz * cyw;
            loc[i][0] = cx + xx; loc[i][1] = cy + yy; loc[i][2] = cz + zz;
        }
        /* now loc[] holds view-space corners relative to the camera origin;
         * call the face painter with the camera as origin and identity basis
         * by temporarily treating corners as world through the basis map. */
        for(int i = 0; i < 8; i++){
            double vx = loc[i][0], vy = loc[i][1], vz = loc[i][2];
            loc[i][0] = camx + rt[0]*vx + up2[0]*vy + fw[0]*vz;
            loc[i][1] = camy + rt[1]*vx + up2[1]*vy + fw[1]*vz;
            loc[i][2] = camz + rt[2]*vx + up2[2]*vy + fw[2]*vz;
        }
        /* faces are world-aligned now: paint with yaw=pitch=0 at origin 0 */
        ccx = 0; ccy = 0; ccz = 0; syaw = 0; spitch = 0;
        /* but loc corners are absolute world; shift by -centre handled by
         * passing centre 0 and treating corners as offsets from 0. */
    }
    static const int F[6][4] = {
        {0,1,2,3}, {5,4,7,6}, {1,5,6,2}, {4,0,3,7}, {3,2,6,7}, {1,0,4,5}
    };
    static const double FN[6][3] = {
        {0,0,-1},{0,0,1},{1,0,0},{-1,0,0},{0,1,0},{0,-1,0}
    };
    static const int FUV[6] = { 0, 0, 1, 1, 2, 2 };
    for(int f = 0; f < 6; f++){
        double fc[4][3];
        double fn2[3] = { FN[f][0], FN[f][1], FN[f][2] };
        for(int i = 0; i < 4; i++) for(int k = 0; k < 3; k++) fc[i][k] = loc[F[f][i]][k];
        if(viewspace){
            /* rotate the normal through the view basis */
            double nn[3];
            rot_nrm(&fn2[0], &fn2[1], &fn2[2], yaw, pitch);
            nn[0] = rt[0]*fn2[0] + up2[0]*fn2[1] + fw[0]*fn2[2];
            nn[1] = rt[1]*fn2[0] + up2[1]*fn2[1] + fw[1]*fn2[2];
            nn[2] = rt[2]*fn2[0] + up2[2]*fn2[1] + fw[2]*fn2[2];
            fn2[0] = nn[0]; fn2[1] = nn[1]; fn2[2] = nn[2];
            box_face(ccx, ccy, ccz, hx, hy, hz, 0, 0, br, bg, bb, mode, fc, fn2[0], fn2[1], fn2[2], FUV[f]);
        } else {
            box_face(ccx, ccy, ccz, hx, hy, hz, syaw, spitch, br, bg, bb, mode, fc, fn2[0], fn2[1], fn2[2], FUV[f]);
        }
    }
}

/* ---------- the Fuss builtins ---------- */
#define BI(name) static Val bi_##name(Val *a, int n)
#define UNUSED_ARGS (void)a; (void)n
BI(m3d_init){
    UNUSED_ARGS; claim();
    int w = (int)fz_numof(a[0]), h = (int)fz_numof(a[1]);
    if(w < 16 || w > 1024 || h < 16 || h > 768) fz_die("m3d_init: size must be 16..1024 by 16..768");
    if(buf && (w != bw || h != bh)) release_all();
    if(!buf){
        buf = kcalloc((size_t)w * (size_t)h, sizeof(u32));
        zb = kcalloc((size_t)w * (size_t)h, sizeof(float));
        bw = w; bh = h;
    }
    if(!buf || !zb) fz_die("m3d_init: out of memory");
    return fz_num(0);
}

/* m3d_sky(colour): the clear (and fog) colour for the frame */
BI(m3d_sky){
    UNUSED_ARGS; claim();
    skycol = (u32)(long long)fz_numof(a[0]) & 0xFFFFFF;
    return fz_num(0);
}

/* m3d_light(ambient, sunx, suny, sunz, fog): ambient 0..1, the sun direction
 * (toward the sun, any length), fog density (0.01 is light haze). */
BI(m3d_light){
    UNUSED_ARGS; claim();
    amb = fz_numof(a[0]);
    if(amb < 0) amb = 0; if(amb > 1) amb = 1;
    sunv[0] = fz_numof(a[1]); sunv[1] = fz_numof(a[2]); sunv[2] = fz_numof(a[3]);
    norm3(sunv);
    fogd = fz_numof(a[4]);
    if(fogd < 0) fogd = 0;
    return fz_num(0);
}

/* m3d_plight(x, y, z, colour, radius, intensity): one coloured lamp for this
 * frame. The list resets each m3d_cam call; at most MAXPL a frame. */
BI(m3d_plight){
    UNUSED_ARGS; claim(); need_buf("m3d_plight");
    if(npl >= MAXPL) return fz_num(0);
    u32 c = (u32)(long long)fz_numof(a[3]) & 0xFFFFFF;
    double inten = fz_numof(a[5]);
    pls[npl].x = fz_numof(a[0]); pls[npl].y = fz_numof(a[1]); pls[npl].z = fz_numof(a[2]);
    pls[npl].r = ((c >> 16) & 255) * inten;
    pls[npl].g = ((c >> 8) & 255) * inten;
    pls[npl].b = (c & 255) * inten;
    pls[npl].rad = fz_numof(a[4]);
    npl++;
    return fz_num(0);
}

/* m3d_cam(x, y, z, yaw, pitch, fovRad): place the eye and clear the frame */
BI(m3d_cam){
    UNUSED_ARGS; claim(); need_buf("m3d_cam");
    camx = fz_numof(a[0]); camy = fz_numof(a[1]); camz = fz_numof(a[2]);
    double yaw = fz_numof(a[3]), pitch = fz_numof(a[4]), fov = fz_numof(a[5]);
    if(fov < 0.15) fov = 0.15;
    if(fov > 2.6) fov = 2.6;
    if(pitch > 1.45) pitch = 1.45;
    if(pitch < -1.45) pitch = -1.45;
    double cp = kcos(pitch);
    fw[0] = cp * ksin(yaw); fw[1] = ksin(pitch); fw[2] = -cp * kcos(yaw);
    rt[0] = kcos(yaw); rt[1] = 0; rt[2] = ksin(yaw);
    up2[0] = rt[1]*fw[2] - rt[2]*fw[1];
    up2[1] = rt[2]*fw[0] - rt[0]*fw[2];
    up2[2] = rt[0]*fw[1] - rt[1]*fw[0];
    norm3(up2);
    /* re-orthogonalise right against the pitched up vector */
    rt[0] = up2[1]*fw[2] - up2[2]*fw[1];
    rt[1] = up2[2]*fw[0] - up2[0]*fw[2];
    rt[2] = up2[0]*fw[1] - up2[1]*fw[0];
    norm3(rt);
    focal = (bh * 0.5) / ktan(fov * 0.5);
    npl = 0;
    for(size_t i = 0; i < (size_t)bw * (size_t)bh; i++){ buf[i] = skycol; zb[i] = 0; }
    return fz_num(0);
}

/* m3d_box(x, y, z, sx, sy, sz, yaw, colour, mode): a box centred at (x,y,z) */
BI(m3d_box){
    UNUSED_ARGS; claim(); need_buf("m3d_box");
    draw_box(fz_numof(a[0]), fz_numof(a[1]), fz_numof(a[2]),
             fz_numof(a[3]), fz_numof(a[4]), fz_numof(a[5]),
             fz_numof(a[6]), 0, (u32)(long long)fz_numof(a[7]) & 0xFFFFFF, (int)fz_numof(a[8]), 0);
    return fz_num(0);
}

/* m3d_box3(x, y, z, sx, sy, sz, yaw, pitch, colour, mode): a tilted box
 * (pitch turns it nose-up about its own right axis; limbs and held guns) */
BI(m3d_box3){
    UNUSED_ARGS; claim(); need_buf("m3d_box3");
    draw_box(fz_numof(a[0]), fz_numof(a[1]), fz_numof(a[2]),
             fz_numof(a[3]), fz_numof(a[4]), fz_numof(a[5]),
             fz_numof(a[6]), fz_numof(a[7]), (u32)(long long)fz_numof(a[8]) & 0xFFFFFF, (int)fz_numof(a[9]), 0);
    return fz_num(0);
}

/* m3d_boxv(x, y, z, sx, sy, sz, yaw, pitch, colour, mode): a box in camera
 * space (x right, y up, z in front of the eye) - the held weapon */
BI(m3d_boxv){
    UNUSED_ARGS; claim(); need_buf("m3d_boxv");
    draw_box(fz_numof(a[0]), fz_numof(a[1]), fz_numof(a[2]),
             fz_numof(a[3]), fz_numof(a[4]), fz_numof(a[5]),
             fz_numof(a[6]), fz_numof(a[7]), (u32)(long long)fz_numof(a[8]) & 0xFFFFFF, (int)fz_numof(a[9]), 1);
    return fz_num(0);
}

/* m3d_wedge(x, y, z, sx, sy, sz, yaw, colour, mode): a ramp block whose top
 * slopes up toward the back (+z local). Centre y is the middle of the block. */
BI(m3d_wedge){
    UNUSED_ARGS; claim(); need_buf("m3d_wedge");
    double cx = fz_numof(a[0]), cy = fz_numof(a[1]), cz = fz_numof(a[2]);
    double hx = fz_numof(a[3]) / 2, hy = fz_numof(a[4]) / 2, hz = fz_numof(a[5]) / 2;
    double yaw = fz_numof(a[6]);
    u32 col = (u32)(long long)fz_numof(a[7]) & 0xFFFFFF;
    int mode = (int)fz_numof(a[8]);
    int br = (int)((col >> 16) & 255), bg = (int)((col >> 8) & 255), bb = (int)(col & 255);
    /* local verts: A B C D bottom, E F top-back */
    static const double L[6][3] = {
        {-1,-1,-1},{1,-1,-1},{1,-1,1},{-1,-1,1},{-1,1,1},{1,1,1}
    };
    double loc[6][3];
    for(int i = 0; i < 6; i++){ loc[i][0] = L[i][0]*hx; loc[i][1] = L[i][1]*hy; loc[i][2] = L[i][2]*hz; }
    /* faces: slope A B F E, back D C F E, left A D E, right B C F */
    static const int F[4][4] = { {0,1,5,4}, {3,2,5,4}, {0,3,4,0}, {1,2,5,1} };
    static const int FN[4] = { 3, 3, 3, 3 };
    (void)FN;
    for(int f = 0; f < 4; f++){
        double fc[4][3];
        int cnt = (f < 2) ? 4 : 3;
        for(int i = 0; i < cnt; i++) for(int k = 0; k < 3; k++) fc[i][k] = loc[F[f][i]][k];
        /* normal from the face itself */
        double e1[3] = { fc[1][0]-fc[0][0], fc[1][1]-fc[0][1], fc[1][2]-fc[0][2] };
        double e2[3] = { fc[2][0]-fc[0][0], fc[2][1]-fc[0][1], fc[2][2]-fc[0][2] };
        double n[3] = { e1[1]*e2[2]-e1[2]*e2[1], e1[2]*e2[0]-e1[0]*e2[2], e1[0]*e2[1]-e1[1]*e2[0] };
        norm3(n);
        double fnn[3] = { n[0], n[1], n[2] };
        rot_nrm(&fnn[0], &fnn[1], &fnn[2], yaw, 0);
        /* cull if the normal points away from the eye */
        double cyw = kcos(yaw), syw = ksin(yaw);
        double mx = (fc[0][0]+fc[1][0]+fc[2][0]) / 3, my = (fc[0][1]+fc[1][1]+fc[2][1]) / 3, mz = (fc[0][2]+fc[1][2]+fc[2][2]) / 3;
        double wmx = cx + mx*cyw - mz*syw, wmy = cy + my, wmz = cz + mx*syw + mz*cyw;
        double tocam = (camx-wmx)*fnn[0] + (camy-wmy)*fnn[1] + (camz-wmz)*fnn[2];
        /* slope/back normals may wind inward; accept either facing for wedges */
        (void)tocam;
        Vtx p[4];
        for(int i = 0; i < cnt; i++){
            double u = fc[i][0] + fc[i][2], v = fc[i][1] + fc[i][2];
            world_vtx(&p[i], cx, cy, cz, fc[i][0], fc[i][1], fc[i][2], yaw, 0, fnn, 0, u, v);
        }
        /* draw both windings' fan (no cull) */
        draw_poly(p, cnt, br, bg, bb, mode);
    }
    return fz_num(0);
}

/* m3d_rect(x, y, w, h, colour, alpha): a see-through rectangle on the view
 * picture (alpha 0..255), in the internal buffer's own pixels */
BI(m3d_rect){
    UNUSED_ARGS; claim(); need_buf("m3d_rect");
    int x0 = (int)fz_numof(a[0]), y0 = (int)fz_numof(a[1]);
    int w = (int)fz_numof(a[2]), h = (int)fz_numof(a[3]);
    u32 c = (u32)(long long)fz_numof(a[4]) & 0xFFFFFF;
    int al = (int)fz_numof(a[5]);
    if(al < 0) al = 0; if(al > 255) al = 255;
    int cr = (int)((c >> 16) & 255), cg = (int)((c >> 8) & 255), cb = (int)(c & 255);
    for(int y = y0; y < y0 + h; y++){
        if(y < 0 || y >= bh) continue;
        for(int x = x0; x < x0 + w; x++){
            if(x < 0 || x >= bw) continue;
            u32 p = buf[(size_t)y * (size_t)bw + (size_t)x];
            int r = (int)((p >> 16) & 255), g = (int)((p >> 8) & 255), b = (int)(p & 255);
            r += (cr - r) * al / 255; g += (cg - g) * al / 255; b += (cb - b) * al / 255;
            buf[(size_t)y * (size_t)bw + (size_t)x] = ((u32)r << 16) | ((u32)g << 8) | (u32)b;
        }
    }
    return fz_num(0);
}

/* m3d_tri(x1,y1,z1, x2,y2,z2, x3,y3,z3, colour, mode): one world-space
 * triangle - the building block of loaded meshes (see mesh.c). The normal
 * comes from the winding, flipped toward the eye for lighting, so either
 * winding draws: editors care about the shape, not who exported it. */
BI(m3d_tri){
    UNUSED_ARGS; claim(); need_buf("m3d_tri");
    double p[3][3];
    for(int i = 0; i < 3; i++) for(int k = 0; k < 3; k++) p[i][k] = fz_numof(a[i * 3 + k]);
    u32 col = (u32)(long long)fz_numof(a[9]) & 0xFFFFFF;
    int mode = (int)fz_numof(a[10]);
    double e1[3] = { p[1][0]-p[0][0], p[1][1]-p[0][1], p[1][2]-p[0][2] };
    double e2[3] = { p[2][0]-p[0][0], p[2][1]-p[0][1], p[2][2]-p[0][2] };
    double nrm[3] = { e1[1]*e2[2]-e1[2]*e2[1], e1[2]*e2[0]-e1[0]*e2[2], e1[0]*e2[1]-e1[1]*e2[0] };
    double len = ksqrt(nrm[0]*nrm[0] + nrm[1]*nrm[1] + nrm[2]*nrm[2]);
    if(len < 1e-12) return fz_num(0);
    nrm[0] /= len; nrm[1] /= len; nrm[2] /= len;
    double cx = (p[0][0] + p[1][0] + p[2][0]) / 3, cy = (p[0][1] + p[1][1] + p[2][1]) / 3, cz = (p[0][2] + p[1][2] + p[2][2]) / 3;
    if((cx - camx) * nrm[0] + (cy - camy) * nrm[1] + (cz - camz) * nrm[2] > 0){ nrm[0] = -nrm[0]; nrm[1] = -nrm[1]; nrm[2] = -nrm[2]; }
    Vtx v[3];
    for(int i = 0; i < 3; i++)
        world_vtx(&v[i], 0, 0, 0, p[i][0], p[i][1], p[i][2], 0, 0, nrm, 0, p[i][2], p[i][1]);
    draw_poly(v, 3, (int)((col >> 16) & 255), (int)((col >> 8) & 255), (int)(col & 255), mode);
    return fz_num(0);
}

/* m3d_seg(x1,y1,z1, x2,y2,z2, colour): a 3D line segment (grid lines, edges,
 * axes gizmos). Depth-tested against the picture; skipped if either end is
 * behind the near plane. */
BI(m3d_seg){
    UNUSED_ARGS; claim(); need_buf("m3d_seg");
    double p[2][3];
    for(int i = 0; i < 2; i++) for(int k = 0; k < 3; k++) p[i][k] = fz_numof(a[i * 3 + k]);
    u32 col = (u32)(long long)fz_numof(a[6]) & 0xFFFFFF;
    Vtx v[2]; SVtx s[2];
    for(int i = 0; i < 2; i++){
        world_vtx(&v[i], 0, 0, 0, p[i][0], p[i][1], p[i][2], 0, 0, sunv, 0, 0, 0);
        if(v[i].vd < NEAR) return fz_num(0);
        to_screen(&v[i], &s[i]);
    }
    int x0 = (int)s[0].sx, y0 = (int)s[0].sy, x1 = (int)s[1].sx, y1 = (int)s[1].sy;
    int dx = x1 >= x0 ? x1 - x0 : x0 - x1, dy = y1 >= y0 ? y1 - y0 : y0 - y1;
    int steps = dx > dy ? dx : dy;
    if(steps < 1) steps = 1;
    for(int i = 0; i <= steps; i++){
        double t = (double)i / steps;
        int x = x0 + (int)((x1 - x0) * t), y = y0 + (int)((y1 - y0) * t);
        if(x < 0 || y < 0 || x >= bw || y >= bh) continue;
        double iw = s[0].iw + (s[1].iw - s[0].iw) * t;
        size_t idx = (size_t)y * (size_t)bw + (size_t)x;
        if(iw > (double)zb[idx]){ zb[idx] = (float)iw; buf[idx] = col; }
    }
    return fz_num(0);
}

/* m3d_write_ppm(name): save the current picture as a binary PPM (P6) on the
 * disk root. Bender's Render button: the frame is whatever the last
 * m3d_cam + draws produced, at the internal resolution. */
BI(m3d_write_ppm){
    UNUSED_ARGS; claim(); need_buf("m3d_write_ppm");
    if(a[0].t != V_STR) fz_die("m3d_write_ppm() expects a string");
    char canon[16];
    if(!fz_canon_path(a[0].s, canon, sizeof canon)) fz_die("m3d_write_ppm: '%s' must be a valid path of 8.3 names", a[0].s);
    u32 cap = 64 + (u32)bw * (u32)bh * 3;
    u8 *out = kmalloc(cap);
    if(!out) fz_die("m3d_write_ppm: out of memory");
    int hn = 0;
    const char *hdr = "P6\n";
    while(*hdr) out[hn++] = (u8)*hdr++;
    char num[16]; int nn = 0; int v = bw;
    if(!v) num[nn++] = '0';
    while(v){ num[nn++] = (char)('0' + v % 10); v /= 10; }
    while(nn) out[hn++] = (u8)num[--nn];
    out[hn++] = ' ';
    nn = 0; v = bh;
    if(!v) num[nn++] = '0';
    while(v){ num[nn++] = (char)('0' + v % 10); v /= 10; }
    while(nn) out[hn++] = (u8)num[--nn];
    const char *tail = "\n255\n";
    while(*tail) out[hn++] = (u8)*tail++;
    for(int i = 0; i < bw * bh; i++){
        out[hn++] = (u8)((buf[i] >> 16) & 255);
        out[hn++] = (u8)((buf[i] >> 8) & 255);
        out[hn++] = (u8)(buf[i] & 255);
    }
    int rc = fat32_write_path(canon, out, (u32)hn);
    kfree(out);
    return fz_bool(rc == 0);
}

/* m3d_present(x, y, w, h): show the picture, stretched to w x h */
BI(m3d_present){
    UNUSED_ARGS; claim(); need_buf("m3d_present");
    fb_blit_over_scaled((i32)fz_numof(a[0]), (i32)fz_numof(a[1]), (u32)fz_numof(a[2]), (u32)fz_numof(a[3]), (u32)bw, (u32)bh, buf);
    return fz_num(0);
}

/* yfount(x, y, text, colour, scale) and yfount_bold(...): the y-fount is the
 * 8x16 font (the same glyphs fb_text2 draws); bold-y-fount is that font
 * emboldened one pixel sideways. Same cell and advance as fb_text2. */
static void draw_yfont(Val *a, int bold){
    if(a[2].t != V_STR) fz_die("yfount expects a string");
    int x = (int)fz_numof(a[0]), y = (int)fz_numof(a[1]), sc = (int)fz_numof(a[4]);
    u32 c = (u32)(long long)fz_numof(a[3]) & 0xFFFFFF;
    if(sc < 1) sc = 1;
    if(sc > 16) sc = 16;
    for(const char *s = a[2].s; *s; s++, x += 8 * sc){
        unsigned char ch = (unsigned char)*s;
        if(ch > 127) ch = '?';
        for(int row = 0; row < 16; row++){
            unsigned char bits = font8x16[ch][row];
            if(bold) bits = (unsigned char)(bits | (bits << 1) | (bits >> 1));
            int col = 0;
            while(col < 8){
                if(bits & (0x80 >> col)){
                    int start = col;
                    while(col < 8 && (bits & (0x80 >> col))) col++;
                    fb_fill_rect((u32)(x + start * sc), (u32)(y + row * sc), (u32)((col - start) * sc), (u32)sc, c);
                } else col++;
            }
        }
    }
}
BI(yfount){ UNUSED_ARGS; draw_yfont(a, 0); return fz_num(0); }
BI(yfount_bold){ UNUSED_ARGS; draw_yfont(a, 1); return fz_num(0); }

const BDef m3d_defs[] = {
    { "m3d_init", 2, bi_m3d_init }, { "m3d_cam", 6, bi_m3d_cam },
    { "m3d_sky", 1, bi_m3d_sky }, { "m3d_light", 5, bi_m3d_light },
    { "m3d_plight", 6, bi_m3d_plight },
    { "m3d_box", 9, bi_m3d_box }, { "m3d_box3", 10, bi_m3d_box3 },
    { "m3d_boxv", 10, bi_m3d_boxv }, { "m3d_wedge", 9, bi_m3d_wedge },
    { "m3d_rect", 6, bi_m3d_rect }, { "m3d_present", 4, bi_m3d_present },
    { "m3d_tri", 11, bi_m3d_tri }, { "m3d_seg", 7, bi_m3d_seg },
    { "m3d_write_ppm", 1, bi_m3d_write_ppm },
    { "yfount", 5, bi_yfount }, { "yfount_bold", 5, bi_yfount_bold },
};
const int m3d_ndefs = (int)(sizeof m3d_defs / sizeof m3d_defs[0]);
