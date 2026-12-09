// Regression checks on the patrol-route overlay and alert perimeter trace.
//
//   1. The overlay polyline never blends a pixel twice - once on a single
//      surface, and again through both the 4-band (112px, current device) and
//      14-band (32px) paths. A double-blended vertex is what turns a hairline
//      into a dotted or doubled-looking line.
//   2. The route drawn is the route walked: a guard is simulated along its
//      patrol and every tile it occupies must lie on the drawn corridor.
//   3. The alert perimeter trace never blends a pixel twice across its
//      straights, corners, joins, or band boundaries.
//
// Build:
//   clang -O2 -std=c11 -I main -I tools/host tools/host/routecheck.c \
//     main/gfx.c main/font.c main/game.c main/guard.c main/level.c \
//     main/level_gen.c main/render.c main/hud.c -lm -o /tmp/routecheck && /tmp/routecheck
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "game.h"
#include "gfx.h"
#define W 368
#define H 448
static uint16_t fb[W*H];

static int build_guard_route(const game_t *g, const guard_def_t *d,
                             gfx_pt_t *pts, int max_pts, char drawn[GRID_H][GRID_W])
{
    int total = 0;
    const int segs = d->cycle ? d->wp_count : d->wp_count - 1;
    for (int seg = 0; seg < segs; seg++) {
        const int a = seg;
        const int b = (seg + 1) % d->wp_count;
        uint8_t px[GRID_W * GRID_H], py[GRID_W * GRID_H];
        const int n = g_find_path(g, d->wx[a], d->wy[a], d->wx[b], d->wy[b],
                                  px, py, GRID_W * GRID_H);
        for (int k = (seg == 0) ? 0 : 1; k < n && total < max_pts; k++) {
            pts[total].x = px[k] * TILE + TILE * 0.5f;
            pts[total].y = py[k] * TILE + TILE * 0.5f;
            if (drawn) drawn[py[k]][px[k]] = 1;
            total++;
        }
    }
    return total;
}

int main(void){
    static game_t g;
    int fails = 0;

    // --- 1) does the polyline ever blend the same pixel twice? ---
    printf("=== double-blend check ===\n");
    for (int L = 0; L < level_count(); L++) {
        game_init(&g); game_load_level(&g, L); g.phase = GS_PLAY;
        for (int i = 0; i < g.guard_count; i++) {
            const guard_def_t *d = g.guards[i].def;
            if (d->wp_count < 2) continue;
            static gfx_pt_t pts[GRID_W*GRID_H];
            const int n = build_guard_route(&g, d, pts, GRID_W*GRID_H, NULL);
            gfx_surf_t s = {.px=fb,.w=W,.h=H,.stride=W,.ox=0,.oy=0};
            gfx_clear(&s, RGB565(0,0,0));
            gfx_polyline_a(&s, pts, n, RGB565(255,255,255), 8);
            // One blend of white over black at a=8 gives a known value;
            // any brighter pixel means it was blended more than once.
            uint16_t once = gfx_blend(RGB565(255,255,255), RGB565(0,0,0), 8);
            int lit=0, doubled=0;
            for (int p=0;p<W*H;p++){
                uint16_t v = gfx_from_dev(fb[p]);
                if (v==0) continue;
                lit++;
                if (v != once) doubled++;
            }
            if (doubled) fails++;
            printf("  L%d g%d: %d lit px, %d double-blended %s\n",
                   L+1, i, lit, doubled, doubled? "<-- OVERLAP":"");
        }
    }

    // --- 2) does the drawn route match the path guards actually walk? ---
    printf("\n=== drawn route vs walked route ===\n");
    for (int L = 0; L < level_count(); L++) {
        game_init(&g); game_load_level(&g, L); g.phase = GS_PLAY;
        for (int i = 0; i < g.guard_count; i++) {
            const guard_def_t *d = g.guards[i].def;
            if (d->wp_count < 2) continue;

            // Mark every segment of the drawn corridor.
            static char drawn[GRID_H][GRID_W];
            static gfx_pt_t pts[GRID_W*GRID_H];
            memset(drawn,0,sizeof(drawn));
            const int n = build_guard_route(&g, d, pts, GRID_W*GRID_H, drawn);

            // Walk one guard along its patrol and record tiles it occupies.
            game_t w; memcpy(&w,&g,sizeof(w));
            w.guard_count = 1;
            w.guards[0] = g.guards[i];
            w.guards[0].x = d->wx[0]*TILE + TILE*0.5f;
            w.guards[0].y = d->wy[0]*TILE + TILE*0.5f;
            w.guards[0].wp = 1;
            w.player.x = -1000; w.player.y = -1000;   // never seen
            int off = 0, steps = 0;
            for (int f=0; f<3600; f++) {
                guard_update(&w, &w.guards[0], 1.0f/60.0f);
                int tx=(int)(w.guards[0].x/TILE), ty=(int)(w.guards[0].y/TILE);
                if (tx>=0&&ty>=0&&tx<GRID_W&&ty<GRID_H) {
                    steps++;
                    if (!drawn[ty][tx]) off++;
                }
                if (w.guards[0].wp == 0 && f > 60) break;   // completed full tour
            }
            if (off) fails++;
            printf("  L%d g%d: drawn=%d tiles, walked frames=%d, off-route=%d %s\n",
                   L+1, i, n, steps, off, off? "<-- MISMATCH":"");
        }
    }
    // --- 3) the same double-blend check through the banded render paths ---
    printf("\n=== banded double-blend check ===\n");
    {
        static uint16_t band[W * 112];
        static int counts[W * H];
        static const int band_hs[] = { 112, 32 };
        for (unsigned bi = 0; bi < sizeof(band_hs) / sizeof(band_hs[0]); bi++) {
            const int bh = band_hs[bi];
            int worst = 0;
            for (int L = 0; L < level_count(); L++) {
                game_init(&g); game_load_level(&g, L); g.phase = GS_PLAY;
                for (int i = 0; i < g.guard_count; i++) {
                    const guard_def_t *d = g.guards[i].def;
                    if (d->wp_count < 2) continue;
                    static gfx_pt_t pts[GRID_W*GRID_H];
                    const int n = build_guard_route(&g, d, pts, GRID_W*GRID_H, NULL);
                    memset(counts,0,sizeof(counts));
                    for (int b=0;b<H/bh;b++){
                        gfx_surf_t s={.px=band,.w=W,.h=bh,.stride=W,.ox=0,.oy=b*bh};
                        gfx_clear(&s, RGB565(0,0,0));
                        gfx_polyline_a(&s, pts, n, RGB565(255,255,255), 8);
                        uint16_t once = gfx_blend(RGB565(255,255,255), RGB565(0,0,0), 8);
                        for (int y=0;y<bh;y++) for(int x=0;x<W;x++){
                            uint16_t v = gfx_from_dev(band[y*W+x]);
                            if (v) counts[(b*bh+y)*W+x] += (v==once)?1:2;
                        }
                    }
                    for (int p=0;p<W*H;p++) if(counts[p]>1) worst++;
                }
            }
            printf("  %d-band (%dpx) worst double-blend count across all routes: %d %s\n",
                   H / bh, bh, worst, worst ? "<-- BUG" : "(clean)");
            if (worst) fails++;
        }
    }

    // --- 4) alert perimeter trace single-blend check ---
    printf("\n=== alert perimeter single-blend check ===\n");
    {
        static uint16_t band[W * 112];
        hud_reset();
        game_init(&g);
        game_load_level(&g, 0);
        g.phase        = GS_PLAY;
        g.bombs_left   = 0;
        g.reveal_paths = false;
        g.menu_open    = false;
        g.max_alert    = 0.74f;

        const uint32_t alpha = (uint32_t)(13.0f + 0.74f * 19.0f);
        const uint16_t once  = gfx_blend(COL_ALERT, RGB565(0, 0, 0), alpha);
        int lit = 0, doubled = 0;

        for (int b = 0; b < H / 112; b++) {
            gfx_surf_t s = {.px = band, .w = W, .h = 112, .stride = W, .ox = 0, .oy = b * 112};
            gfx_clear(&s, RGB565(0, 0, 0));
            hud_render(&s, &g);
            for (int p = 0; p < W * 112; p++) {
                uint16_t v = gfx_from_dev(band[p]);
                if (v == 0) continue;
                lit++;
                if (v != once) doubled++;
            }
        }
        printf("  alert=0.74 (4-band 112px): %d lit px, %d double-blended %s\n",
               lit, doubled, (lit <= 500 || doubled) ? "<-- BUG" : "(clean)");
        if (lit <= 500 || doubled) fails++;
    }

    printf("\n%s\n", fails ? "FAILURES" : "all route checks passed");
    return fails ? 1 : 0;
}
