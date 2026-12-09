// Multi-persona real-engine difficulty validator for Stealth.
//
// Runs the actual C simulation (game.c, guard.c, hud.c) across every stage
// using four distinct player personas — emphasizing top-speed (256 px/s) play
// with real sprint footstep noise (NOISE_TILES_RUN = 4) and real chase speed
// matching — across multiple guard-cycle entry phases.
//
// Usage:
//   simval                 # full 100-stage report (deciles + correlation)
//   simval --csv           # per-stage CSV rows (for generator ranking/curation)
//   simval --stdin         # evaluate candidate stages streamed on stdin
//
// Build:
//   clang -O2 -std=c11 -I main -I tools/host tools/host/simval.c \
//     main/gfx.c main/font.c main/game.c main/guard.c main/level.c \
//     main/level_gen.c main/render.c main/hud.c -lm -o /tmp/simval
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "game.h"
#include "touch.h"

#define DT         (1.0f / 50.0f)   // matches the 50 FPS hardware loop
#define MAX_FRAMES (75 * 50)        // 75s timeout per attempt
#define WALK_MAG   0.68f            // just under SPRINT_THRESHOLD (0.72)
#define SPRINT_MAG 1.00f            // full 256 px/s top speed (loud footsteps)

typedef enum {
    P_RUSHER = 0,       // blind full-speed sprint, no cover waits, no bombs
    P_SPEEDRUNNER,      // sprints at top speed whenever corridor ahead is clear,
                        // uses brief cover waits and bombs when pinned
    P_TACTICAL_SPRINT,  // sprints at top speed across open ground, drops to
                        // silent walk near guards, uses cover + bombs + kiting
    P_CAUTIOUS,         // silent walker with patient cover timing and bombs
    P_COUNT
} persona_t;

static float wrapa(float a)
{
    while (a >  3.14159265f) a -= 6.2831853f;
    while (a < -3.14159265f) a += 6.2831853f;
    return a;
}

static int seen_by(const game_t *g, float x, float y, float margin)
{
    for (int i = 0; i < g->guard_count; i++) {
        const guard_t *gd = &g->guards[i];
        const float dx = x - gd->x, dy = y - gd->y;
        const float d = sqrtf(dx * dx + dy * dy);
        if (d > GUARD_RANGE + margin * 36.0f) continue;
        if (d > 1.0f && fabsf(wrapa(atan2f(dy, dx) - gd->facing)) > GUARD_FOV * 0.5f + margin) {
            continue;
        }
        if (g_line_clear(g, gd->x, gd->y, x, y)) return i;
    }
    return -1;
}

static float nearest_guard_dist(const game_t *g, float x, float y)
{
    float best = 1e9f;
    for (int i = 0; i < g->guard_count; i++) {
        const float d = hypotf(g->guards[i].x - x, g->guards[i].y - y);
        if (d < best) best = d;
    }
    return best;
}

static bool pick_throw(const game_t *g, int guard, float *tx, float *ty)
{
    uint8_t px[GRID_W * GRID_H], py[GRID_W * GRID_H];
    const int gx = (int)(g->guards[guard].x / TILE);
    const int gy = (int)(g->guards[guard].y / TILE);
    float best = -1.0f;
    for (int y = 1; y < GRID_H - 1; y++) {
        for (int x = 1; x < GRID_W - 1; x++) {
            if (g_tile_solid(g, x, y)) continue;
            const int n = g_find_path(g, gx, gy, x, y, px, py, GRID_W * GRID_H);
            if (n < 5 || n > NOISE_TILES_BOMB - 1) continue;
            const float cx = x * TILE + 8.0f, cy = y * TILE + 8.0f;
            const float d = hypotf(cx - g->player.x, cy - g->player.y);
            if (d > best) { best = d; *tx = cx; *ty = cy; }
        }
    }
    return best > 0.0f;
}

// Find an adjacent walkable cover tile not seen by any guard, used when exposed.
static bool pick_cover(const game_t *g, float *cx_out, float *cy_out)
{
    const int sx = (int)(g->player.x / TILE), sy = (int)(g->player.y / TILE);
    static const int dxs[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    static const int dys[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    float best = 1e9f;
    bool found = false;
    for (int r = 1; r <= 3 && !found; r++) {
        for (int i = 0; i < 8; i++) {
            const int nx = sx + dxs[i] * r, ny = sy + dys[i] * r;
            if (g_tile_solid(g, nx, ny)) continue;
            const float wx = nx * TILE + 8.0f, wy = ny * TILE + 8.0f;
            if (seen_by(g, wx, wy, 0.05f) >= 0) continue;
            uint8_t px[32], py[32];
            const int n = g_find_path(g, sx, sy, nx, ny, px, py, 32);
            if (n >= 2 && (float)n < best) {
                best = (float)n;
                *cx_out = px[1] * TILE + 8.0f;
                *cy_out = py[1] * TILE + 8.0f;
                found = true;
            }
        }
    }
    return found;
}

typedef struct {
    bool  cleared;
    bool  caught;
    float time;
    float peak_alert;
    float sprint_frac;
    int   bombs_used;
    int   waits;
    int   detects;
} run_res_t;

// Runs a level_def_t directly (works for both g_levels_gen and stdin candidates).
static run_res_t simulate_stage(const level_def_t *lvl, persona_t persona, int start_delay_frames)
{
    static game_t g;
    touch_state_t ts = {0};
    game_input_t  in = {0};

    // Load level manually so we can test arbitrary level_def_t pointers too.
    memset(&g, 0, sizeof(g));
    g.lvl = lvl;
    for (int y = 0; y < GRID_H; y++) {
        for (int x = 0; x < GRID_W; x++) {
            const char c = lvl->rows[y][x];
            if (c == '#') g.tiles[y][x] = T_WALL;
            else if (c == '@') { g.player.x = x * TILE + 8.0f; g.player.y = y * TILE + 8.0f; }
            else if (c == 'H' && g.hostage_count < MAX_HOSTAGES) {
                hostage_t *h = &g.hostages[g.hostage_count++];
                h->x = x * TILE + 8.0f; h->y = y * TILE + 8.0f; h->active = true;
            } else if (c == 'E') { g.exit_tx = x; g.exit_ty = y; }
        }
    }
    g.guard_count = (lvl->guard_count > MAX_GUARDS) ? MAX_GUARDS : lvl->guard_count;
    for (int i = 0; i < g.guard_count; i++) {
        const guard_def_t *gd = &lvl->guards[i];
        guard_t *gu = &g.guards[i];
        gu->def    = gd;
        gu->x      = gd->wx[0] * TILE + 8.0f;
        gu->y      = gd->wy[0] * TILE + 8.0f;
        gu->wp     = (gd->wp_count > 1) ? 1 : 0;
        gu->wp_dir = 1;
        gu->mode   = GM_PATROL;
        gu->facing = atan2f((float)(gd->wy[gu->wp] - gd->wy[0]),
                            (float)(gd->wx[gu->wp] - gd->wx[0]));
    }
    g.bombs_left = lvl->bombs;
    g.exit_open  = (g.hostage_count == 0);
    g.phase      = GS_PLAY;
    hud_reset();

    // Advance guards to a different phase before the player starts moving.
    for (int i = 0; i < start_delay_frames && g.phase == GS_PLAY; i++) {
        memset(&in, 0, sizeof(in));
        game_update(&g, DT, &in);
    }

    run_res_t res = {0};
    int wait = 0, throw_frames = 0, move_frames = 0, sprint_frames = 0;
    float btx = 0, bty = 0;
    uint8_t px[GRID_W * GRID_H], py[GRID_W * GRID_H];

    for (int f = 0; f < MAX_FRAMES && g.phase == GS_PLAY; f++) {
        float mx = 0.0f, my = 0.0f;
        bool finger = false;
        int fx = 0, fy = 0;

        if (throw_frames > 0) {
            throw_frames--;
            finger = (throw_frames > 0);
            fx = (int)btx; fy = (int)bty;
        } else {
            const int sx = (int)(g.player.x / TILE), sy = (int)(g.player.y / TILE);
            int tx = g.exit_tx, ty = g.exit_ty, best = 1 << 30;
            for (int i = 0; i < g.hostage_count; i++) {
                if (!g.hostages[i].active) continue;
                const int hx = (int)(g.hostages[i].x / TILE);
                const int hy = (int)(g.hostages[i].y / TILE);
                const int n = g_find_path(&g, sx, sy, hx, hy, px, py, GRID_W * GRID_H);
                if (n > 0 && n < best) { best = n; tx = hx; ty = hy; }
            }
            const int n = g_find_path(&g, sx, sy, tx, ty, px, py, GRID_W * GRID_H);
            float goal_x = tx * TILE + 8.0f, goal_y = ty * TILE + 8.0f;
            float ahead_x = goal_x, ahead_y = goal_y;
            if (n >= 2) {
                goal_x = px[1] * TILE + 8.0f;
                goal_y = py[1] * TILE + 8.0f;
                const int k = (n > 3) ? 3 : n - 1;
                ahead_x = px[k] * TILE + 8.0f;
                ahead_y = py[k] * TILE + 8.0f;
            }

            const bool exposed = (seen_by(&g, g.player.x, g.player.y, 0.0f) >= 0);
            const float margin = (persona == P_SPEEDRUNNER) ? 0.06f : 0.12f;
            int blocker = seen_by(&g, goal_x, goal_y, margin);
            if (blocker < 0 && persona != P_SPEEDRUNNER) {
                blocker = seen_by(&g, ahead_x, ahead_y, margin);
            } else if (blocker < 0 && persona == P_SPEEDRUNNER && n >= 3) {
                // Speedrunner only checks 2 tiles ahead, willing to dash through tight gaps.
                blocker = seen_by(&g, px[2] * TILE + 8.0f, py[2] * TILE + 8.0f, margin);
            }

            bool should_move = true;
            float mag = SPRINT_MAG;

            if (persona == P_RUSHER) {
                // Pure top-speed sprint, never stops, never throws.
                mag = SPRINT_MAG;
            } else if (persona == P_SPEEDRUNNER) {
                // Sprints at top speed whenever path opens; waits briefly if blocked,
                // throws bomb after a short wait (45 frames = 0.9s).
                if (!exposed && blocker >= 0) {
                    wait++;
                    res.waits++;
                    if (wait > 45 && g.bombs_left > 0 && !g.bomb.active &&
                        pick_throw(&g, blocker, &btx, &bty)) {
                        throw_frames = 3;
                        res.bombs_used++;
                        wait = 0;
                        finger = true; fx = (int)btx; fy = (int)bty;
                    }
                    should_move = false;
                } else {
                    wait = 0;
                    mag = SPRINT_MAG;
                }
            } else if (persona == P_TACTICAL_SPRINT) {
                // Sprints at top speed across open ground, ducks to cover if spotted,
                // slows to silent walk only within ~4.5 tiles of a calm guard so
                // footsteps don't pull them, throws bombs when blocked.
                if (exposed && g.max_alert > 0.25f) {
                    float cx, cy;
                    if (pick_cover(&g, &cx, &cy)) {
                        goal_x = cx; goal_y = cy;
                    }
                    mag = SPRINT_MAG;   // sprint to break LOS fast!
                    wait = 0;
                } else if (!exposed && blocker >= 0) {
                    wait++;
                    res.waits++;
                    if (wait > 65 && g.bombs_left > 0 && !g.bomb.active &&
                        pick_throw(&g, blocker, &btx, &bty)) {
                        throw_frames = 3;
                        res.bombs_used++;
                        wait = 0;
                        finger = true; fx = (int)btx; fy = (int)bty;
                    }
                    should_move = false;
                } else {
                    wait = 0;
                    const float gd = nearest_guard_dist(&g, g.player.x, g.player.y);
                    // Sprint whenever guards aren't right next to us (or if chasing).
                    bool any_chase = false;
                    for (int i = 0; i < g.guard_count; i++) {
                        if (g.guards[i].mode == GM_CHASE) any_chase = true;
                    }
                    mag = (any_chase || gd > 4.6f * TILE) ? SPRINT_MAG : WALK_MAG;
                }
            } else { // P_CAUTIOUS
                if (!exposed && blocker >= 0) {
                    wait++;
                    res.waits++;
                    if (wait > 75 && g.bombs_left > 0 && !g.bomb.active &&
                        pick_throw(&g, blocker, &btx, &bty)) {
                        throw_frames = 3;
                        res.bombs_used++;
                        wait = 0;
                        finger = true; fx = (int)btx; fy = (int)bty;
                    }
                    should_move = false;
                } else {
                    wait = 0;
                    mag = WALK_MAG;
                }
            }

            if (should_move) {
                const float dx = goal_x - g.player.x, dy = goal_y - g.player.y;
                const float d = hypotf(dx, dy);
                if (d > 0.5f) {
                    mx = dx / d * mag;
                    my = dy / d * mag;
                    move_frames++;
                    if (mag >= SPRINT_THRESHOLD) sprint_frames++;
                }
            }
        }

        const bool was = ts.down;
        ts.down     = finger;
        ts.pressed  = finger && !was;
        ts.released = !finger && was;
        if (finger) { ts.x = (int16_t)fx; ts.y = (int16_t)fy; }
        if (ts.pressed) { ts.down_x = (int16_t)fx; ts.down_y = (int16_t)fy; }

        hud_build_input(&in, &ts, mx, my, false, &g, DT);
        game_update(&g, DT, &in);
        if (g.max_alert > res.peak_alert) res.peak_alert = g.max_alert;
        if (g.events & EV_DETECT) res.detects++;
    }

    res.cleared     = (g.phase == GS_CLEAR);
    res.caught      = (g.phase == GS_CAUGHT);
    res.time        = g.level_time - (float)start_delay_frames * DT;
    res.sprint_frac = move_frames ? ((float)sprint_frames / (float)move_frames) : 0.0f;
    return res;
}

typedef struct {
    float clear_rate[P_COUNT];
    float avg_peak[P_COUNT];
    float avg_time[P_COUNT];
    float avg_bombs[P_COUNT];
    float avg_sprint[P_COUNT];
    float avg_detects[P_COUNT];
    float sim_diff;     // composite empirical difficulty 0..1
    bool  solvable;     // cleared at least once by tactical_sprint or cautious or speedrunner
    bool  spawn_safe;   // matches smoke.c: 0 alert for first 1.5s standing still, no guard < 40px
} stage_metrics_t;

static bool check_spawn_safe(const level_def_t *lvl)
{
    static game_t g;
    memset(&g, 0, sizeof(g));
    g.lvl = lvl;
    for (int y = 0; y < GRID_H; y++) {
        for (int x = 0; x < GRID_W; x++) {
            const char c = lvl->rows[y][x];
            if (c == '#') g.tiles[y][x] = T_WALL;
            else if (c == '@') { g.player.x = x * TILE + 8.0f; g.player.y = y * TILE + 8.0f; }
            else if (c == 'H' && g.hostage_count < MAX_HOSTAGES) {
                hostage_t *h = &g.hostages[g.hostage_count++];
                h->x = x * TILE + 8.0f; h->y = y * TILE + 8.0f; h->active = true;
            } else if (c == 'E') { g.exit_tx = x; g.exit_ty = y; }
        }
    }
    g.guard_count = (lvl->guard_count > MAX_GUARDS) ? MAX_GUARDS : lvl->guard_count;
    for (int i = 0; i < g.guard_count; i++) {
        const guard_def_t *gd = &lvl->guards[i];
        guard_t *gu = &g.guards[i];
        gu->def    = gd;
        gu->x      = gd->wx[0] * TILE + 8.0f;
        gu->y      = gd->wy[0] * TILE + 8.0f;
        gu->wp     = (gd->wp_count > 1) ? 1 : 0;
        gu->wp_dir = 1;
        gu->mode   = GM_PATROL;
        gu->facing = atan2f((float)(gd->wy[gu->wp] - gd->wy[0]),
                            (float)(gd->wx[gu->wp] - gd->wx[0]));
        if (hypotf(gu->x - g.player.x, gu->y - g.player.y) < 44.0f) return false;
    }
    g.bombs_left = lvl->bombs;
    g.exit_open  = (g.hostage_count == 0);
    g.phase      = GS_PLAY;

    // Mirror smoke.c (90 frames at 60Hz = 1.5s) AND check 100 frames at 50Hz = 2.0s.
    game_input_t in = {0};
    for (int f = 0; f < 90; f++) {
        game_update(&g, 1.0f / 60.0f, &in);
        if (g.max_alert > 0.0f || g.phase != GS_PLAY) return false;
    }
    float moved = 0.0f;
    for (int i = 0; i < g.guard_count; i++) {
        const guard_def_t *d = g.guards[i].def;
        moved += hypotf(g.guards[i].x - (d->wx[0] * TILE + 8.0f),
                        g.guards[i].y - (d->wy[0] * TILE + 8.0f));
    }
    if (g.guard_count && moved < 1.0f) return false;
    return true;
}

static stage_metrics_t eval_level(const level_def_t *lvl, int n_phases)
{
    static const int PHASES[8] = { 0, 55, 115, 185, 260, 345, 435, 530 };
    if (n_phases > 8) n_phases = 8;
    stage_metrics_t m = {0};
    m.spawn_safe = check_spawn_safe(lvl);

    for (int p = 0; p < P_COUNT; p++) {
        int clears = 0;
        float sum_peak = 0, sum_time = 0, sum_bombs = 0, sum_sprint = 0, sum_det = 0;
        for (int k = 0; k < n_phases; k++) {
            const run_res_t r = simulate_stage(lvl, (persona_t)p, PHASES[k]);
            if (r.cleared) clears++;
            sum_peak   += r.peak_alert;
            sum_time   += r.time;
            sum_bombs  += (float)r.bombs_used;
            sum_sprint += r.sprint_frac;
            sum_det    += (float)r.detects;
        }
        m.clear_rate[p]  = (float)clears / (float)n_phases;
        m.avg_peak[p]    = sum_peak / (float)n_phases;
        m.avg_time[p]    = sum_time / (float)n_phases;
        m.avg_bombs[p]   = sum_bombs / (float)n_phases;
        m.avg_sprint[p]  = sum_sprint / (float)n_phases;
        m.avg_detects[p] = sum_det / (float)n_phases;
    }

    m.solvable = (m.clear_rate[P_SPEEDRUNNER] > 0.0f ||
                  m.clear_rate[P_TACTICAL_SPRINT] > 0.0f ||
                  m.clear_rate[P_CAUTIOUS] > 0.0f);

    // Composite empirical difficulty (higher = harder), centered on top-speed play:
    //   - heavily weights blind rusher & speedrunner failure (punishes rush-cheesable maps)
    //   - tracks tactical sprint failure, peak alert pressure, bomb use, and run duration
    //   - light weight on cautious failure so slow wait-traps don't outrank real stealth gauntlets
    const float rush_fail  = 1.0f - m.clear_rate[P_RUSHER];
    const float speed_fail = 1.0f - m.clear_rate[P_SPEEDRUNNER];
    const float tact_fail  = 1.0f - m.clear_rate[P_TACTICAL_SPRINT];
    const float caut_fail  = 1.0f - m.clear_rate[P_CAUTIOUS];
    const float pressure   = 0.50f * m.avg_peak[P_SPEEDRUNNER] +
                             0.35f * m.avg_peak[P_TACTICAL_SPRINT] +
                             0.15f * m.avg_peak[P_RUSHER];
    const float bomb_use   = fminf(1.0f, (m.avg_bombs[P_SPEEDRUNNER] + m.avg_bombs[P_TACTICAL_SPRINT]) / 3.0f);
    const float time_term  = fminf(1.0f, m.avg_time[P_TACTICAL_SPRINT] / 35.0f);

    m.sim_diff = 0.30f * rush_fail +
                 0.28f * speed_fail +
                 0.16f * tact_fail +
                 0.04f * caut_fail +
                 0.12f * pressure +
                 0.05f * bomb_use +
                 0.05f * time_term;
    return m;
}

// Parse one candidate stage from stdin for generator batch evaluation:
//   LEVEL <id> <bombs> <guard_count>
//   <28 rows of 23 chars>
//   <guard_count lines: wp_count cycle dwell wx0 wy0 wx1 wy1 ...>
static bool read_candidate(FILE *fp, int *out_id, level_def_t *lvl,
                           char rows_buf[GRID_H][GRID_W + 4])
{
    char tag[32];
    int id, bombs, gc;
    if (fscanf(fp, "%31s %d %d %d", tag, &id, &bombs, &gc) != 4) return false;
    if (strcmp(tag, "LEVEL") != 0) return false;
    memset(lvl, 0, sizeof(*lvl));
    lvl->name = "CAND";
    lvl->hint = "";
    lvl->bombs = (uint8_t)bombs;
    lvl->guard_count = (uint8_t)(gc > MAX_GUARDS ? MAX_GUARDS : gc);
    for (int y = 0; y < GRID_H; y++) {
        if (fscanf(fp, "%25s", rows_buf[y]) != 1) return false;
        lvl->rows[y] = rows_buf[y];
    }
    for (int i = 0; i < gc; i++) {
        int wc, cyc;
        float dwell;
        if (fscanf(fp, "%d %d %f", &wc, &cyc, &dwell) != 3) return false;
        guard_def_t *gd = (i < MAX_GUARDS) ? &lvl->guards[i] : NULL;
        if (gd) {
            gd->wp_count = (uint8_t)(wc > MAX_WAYPOINTS ? MAX_WAYPOINTS : wc);
            gd->cycle    = (cyc != 0);
            gd->dwell    = dwell;
        }
        for (int k = 0; k < wc; k++) {
            int wx, wy;
            if (fscanf(fp, "%d %d", &wx, &wy) != 2) return false;
            if (gd && k < MAX_WAYPOINTS) {
                gd->wx[k] = (uint8_t)wx;
                gd->wy[k] = (uint8_t)wy;
            }
        }
    }
    *out_id = id;
    return true;
}

static double pearson(const double *x, const double *y, int n)
{
    double sx = 0, sy = 0;
    for (int i = 0; i < n; i++) { sx += x[i]; sy += y[i]; }
    const double mx = sx / n, my = sy / n;
    double num = 0, dx2 = 0, dy2 = 0;
    for (int i = 0; i < n; i++) {
        const double a = x[i] - mx, b = y[i] - my;
        num += a * b; dx2 += a * a; dy2 += b * b;
    }
    return (dx2 > 0 && dy2 > 0) ? num / sqrt(dx2 * dy2) : 0.0;
}

int main(int argc, char **argv)
{
    bool csv = false, from_stdin = false;
    int phases = 6;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--csv")) csv = true;
        else if (!strcmp(argv[i], "--stdin")) from_stdin = true;
        else if (!strcmp(argv[i], "--phases") && i + 1 < argc) phases = atoi(argv[++i]);
    }

    if (from_stdin) {
        int id;
        level_def_t lvl;
        char rows_buf[GRID_H][GRID_W + 4];
        while (read_candidate(stdin, &id, &lvl, rows_buf)) {
            const stage_metrics_t m = eval_level(&lvl, phases);
            printf("%d %.4f %d %d %.3f %.3f %.3f %.3f %.3f %.3f %.2f %.2f %.2f\n",
                   id, (double)m.sim_diff, m.solvable ? 1 : 0, m.spawn_safe ? 1 : 0,
                   (double)m.clear_rate[P_RUSHER],
                   (double)m.clear_rate[P_SPEEDRUNNER],
                   (double)m.clear_rate[P_TACTICAL_SPRINT],
                   (double)m.clear_rate[P_CAUTIOUS],
                   (double)m.avg_peak[P_SPEEDRUNNER],
                   (double)m.avg_peak[P_TACTICAL_SPRINT],
                   (double)m.avg_time[P_TACTICAL_SPRINT],
                   (double)m.avg_bombs[P_SPEEDRUNNER],
                   (double)m.avg_sprint[P_TACTICAL_SPRINT]);
        }
        return 0;
    }

    const int N = level_count();
    double xs[200], ds[200], r_rush[200], r_spd[200], r_tact[200], r_caut[200];
    int unsolvable = 0;

    if (csv) {
        printf("stage,guards,hostages,bombs,sim_diff,solvable,rush_clr,spd_clr,tact_clr,caut_clr,spd_peak,tact_peak,tact_time,tact_sprint\n");
    }

    stage_metrics_t all[200];
    for (int i = 0; i < N; i++) {
        const level_def_t *L = level_get(i);
        all[i] = eval_level(L, phases);
        xs[i]     = (double)(i + 1);
        ds[i]     = (double)all[i].sim_diff;
        r_rush[i] = (double)all[i].clear_rate[P_RUSHER];
        r_spd[i]  = (double)all[i].clear_rate[P_SPEEDRUNNER];
        r_tact[i] = (double)all[i].clear_rate[P_TACTICAL_SPRINT];
        r_caut[i] = (double)all[i].clear_rate[P_CAUTIOUS];
        if (!all[i].solvable) unsolvable++;

        if (csv) {
            int hc = 0;
            for (int y = 0; y < GRID_H; y++)
                for (int x = 0; x < GRID_W; x++)
                    if (L->rows[y][x] == 'H') hc++;
            printf("%d,%d,%d,%d,%.4f,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f,%.2f\n",
                   i + 1, L->guard_count, hc, L->bombs,
                   (double)all[i].sim_diff, all[i].solvable ? 1 : 0,
                   r_rush[i], r_spd[i], r_tact[i], r_caut[i],
                   (double)all[i].avg_peak[P_SPEEDRUNNER],
                   (double)all[i].avg_peak[P_TACTICAL_SPRINT],
                   (double)all[i].avg_time[P_TACTICAL_SPRINT],
                   (double)all[i].avg_sprint[P_TACTICAL_SPRINT]);
        }
    }
    if (csv) return 0;

    printf("Simulated %d stages x %d phases x 4 personas (%d real-engine runs, top speed %.0f px/s)\n\n",
           N, phases, N * phases * P_COUNT, (double)PLAYER_MAX_SPEED);
    printf("Decile   SimDiff   Rusher%%   Speedrun%%   TactSprint%%   Cautious%%   SpdPeak   TactTime  Sprint%%\n");
    double dec_diff[10];
    for (int d = 0; d < 10; d++) {
        const int a = d * 10, b = (d + 1) * 10;
        double sd = 0, rr = 0, rs = 0, rt = 0, rc = 0, pk = 0, tm = 0, sf = 0;
        for (int i = a; i < b; i++) {
            sd += all[i].sim_diff;
            rr += all[i].clear_rate[P_RUSHER];
            rs += all[i].clear_rate[P_SPEEDRUNNER];
            rt += all[i].clear_rate[P_TACTICAL_SPRINT];
            rc += all[i].clear_rate[P_CAUTIOUS];
            pk += all[i].avg_peak[P_SPEEDRUNNER];
            tm += all[i].avg_time[P_TACTICAL_SPRINT];
            sf += all[i].avg_sprint[P_TACTICAL_SPRINT];
        }
        dec_diff[d] = sd / 10.0;
        printf("%2d-%3d    %.3f     %5.1f%%      %5.1f%%        %5.1f%%      %5.1f%%     %.2f      %5.1fs    %4.0f%%\n",
               a + 1, b, sd / 10.0, rr * 10.0, rs * 10.0, rt * 10.0, rc * 10.0,
               pk / 10.0, tm / 10.0, sf * 10.0);
    }

    int dec_inc = 0;
    for (int d = 0; d < 9; d++) if (dec_diff[d + 1] > dec_diff[d]) dec_inc++;
    printf("\nStage-vs-SimDiff correlation r = %+.3f\n", pearson(xs, ds, N));
    printf("Stage-vs-Speedrun clear rate r = %+.3f\n", pearson(xs, r_spd, N));
    printf("Stage-vs-TactSprint clear    r = %+.3f\n", pearson(xs, r_tact, N));
    printf("Stage-vs-Rusher clear rate   r = %+.3f\n", pearson(xs, r_rush, N));
    printf("Decile steps increasing: %d / 9\n", dec_inc);
    printf("Unsolvable stages (0 clears across all personas): %d\n", unsolvable);
    return 0;
}
