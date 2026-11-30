#include "hud_nav_road.h"
#include <math.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

/* Координаты дороги P4 467×180, ракурс за 100 м. На S3 прямоугольник
   заканчивается выше поворотника и оставляет строку дистанции под собой. */
enum { ROAD_W = 192, ROAD_H = 96, APPROACH_POINTS = 17, EXIT_POINTS = 25 };
static const float bend = 120.f / 128.f;
static const float radians[HUD_NAV_COURSES] = {0, -.785398f, -1.570796f, -2.356194f,
                                                .785398f, 1.570796f, 2.356194f};

typedef struct { float x, y; } Point;
typedef struct { Point center, normal; float half; } Section;
typedef struct { uint8_t lane, course; } Exit;
typedef struct { Exit paths[HUD_NAV_MAX_LANES]; unsigned count; } Group;
enum { LEFT, STRAIGHT, RIGHT, APPROACH_ONLY, UNSELECTED };
typedef struct {
    lv_color_t pixels[ROAD_W * ROAD_H];
    uint8_t bed[(ROAD_W * ROAD_H + 7) / 8];
} RoadBuffer;

static RoadBuffer *buffer;
static lv_img_dsc_t image;
static const NavImg *last_icon;
static struct {
    uint8_t main, course, count;
    HudNavLane lanes[HUD_NAV_MAX_LANES];
} last;

static Point add(Point a, Point b) { return (Point){a.x + b.x, a.y + b.y}; }
static Point sub(Point a, Point b) { return (Point){a.x - b.x, a.y - b.y}; }
static Point scale(Point p, float s) { return (Point){p.x * s, p.y * s}; }
static float length(Point p) { return sqrtf(p.x * p.x + p.y * p.y); }
static float ease(float t) { return t * t * (3.f - 2.f * t); }
static float half_width(unsigned count, float d)
{
    return fminf(36, 216.f / count) * (.028f + .972f * powf(fmaxf(0, d), 1.12f));
}
static float lane_x(float i, unsigned count, float half)
{
    return 234.f + (2.f * i - count) * half;
}
static Point project(Point p)
{
    return (Point){p.x * (ROAD_W - 1) / 467.f, p.y * (ROAD_H - 1) / 180.f};
}
static bool road_pixel(int x, int y)
{
    if (x < 0 || x >= ROAD_W || y < 0 || y >= ROAD_H) return false;
    unsigned i = y * ROAD_W + x;
    return (buffer->bed[i / 8] & (1u << (i % 8))) != 0;
}

/* Scanline по центрам пикселей. Цвет NULL добавляет фигуру в общую маску полотна. */
static void polygon(const Point *points, unsigned n, const lv_color_t *color)
{
    Point p[4];
    float top = ROAD_H, bottom = 0;
    for (unsigned i = 0; i < n; ++i) {
        p[i] = project(points[i]);
        top = fminf(top, p[i].y);
        bottom = fmaxf(bottom, p[i].y);
    }
    int first = (int)fmaxf(0, ceilf(top - .5f));
    int end = (int)fminf(ROAD_H, ceilf(bottom - .5f));
    for (int y = first; y < end; ++y) {
        float center = y + .5f, left = ROAD_W, right = 0;
        for (unsigned i = 0, j = n - 1; i < n; j = i++) {
            Point a = p[j], b = p[i];
            if ((a.y > center) == (b.y > center)) continue;
            float x = a.x + (center - a.y) * (b.x - a.x) / (b.y - a.y);
            left = fminf(left, x);
            right = fmaxf(right, x);
        }
        int x0 = (int)fmaxf(0, ceilf(left - .5f));
        int x1 = (int)fminf(ROAD_W, ceilf(right - .5f));
        for (int x = x0; x < x1; ++x) {
            unsigned i = y * ROAD_W + x;
            if (color) buffer->pixels[i] = *color;
            else buffer->bed[i / 8] |= 1u << (i % 8);
        }
    }
}

static void stroke(Point a, Point b, lv_color_t color)
{
    a = project(a);
    b = project(b);
    Point d = sub(b, a);
    int steps = (int)ceilf(fmaxf(fabsf(d.x), fabsf(d.y)));
    for (int i = 0; i <= steps; ++i) {
        Point p = steps ? add(a, scale(d, (float)i / steps)) : a;
        int x = (int)floorf(p.x), y = (int)floorf(p.y);
        if (road_pixel(x, y)) buffer->pixels[y * ROAD_W + x] = color;
    }
}

static void band_segment(Section a, Section b, float fraction, const lv_color_t *color)
{
    Point na = scale(a.normal, a.half * fraction);
    Point nb = scale(b.normal, b.half * fraction);
    Point p[] = {sub(a.center, na), add(a.center, na), add(b.center, nb), sub(b.center, nb)};
    polygon(p, 4, color);
}

static Point edge(Section s) { return add(s.center, scale(s.normal, s.half)); }

static void dashes(const Section *path, unsigned n, bool approach)
{
    static const unsigned approach_ranges[][2] = {{1, 5}, {8, 12}, {14, 16}};
    static const unsigned exit_ranges[][2] = {{3, 6}, {10, 13}, {16, 19}, {21, 23}};
    const unsigned (*ranges)[2] = approach ? approach_ranges : exit_ranges;
    lv_color_t color = lv_color_hex(0x658593);
    for (unsigned r = 0; r < (approach ? 3u : 4u); ++r)
        for (unsigned i = ranges[r][0]; i < ranges[r][1] && i + 1 < n; ++i)
            stroke(edge(path[i]), edge(path[i + 1]), color);
}

static void arrow(const Section *path, unsigned n)
{
    float distance[EXIT_POINTS];
    distance[0] = 0;
    for (unsigned i = 1; i < n; ++i)
        distance[i] = distance[i - 1] + length(sub(path[i].center, path[i - 1].center));
    unsigned tip = n - 1;
    while (tip > 2 && (distance[n - 1] - distance[tip] < 14 ||
                       path[tip].center.y < 30 || path[tip].half < 5.5f)) --tip;
    unsigned neck = tip - 1;
    while (neck > 0 && distance[tip] - distance[neck] < 13) --neck;

    lv_color_t color = lv_color_white();
    for (unsigned i = 0; i < neck; ++i)
        band_segment(path[i], path[i + 1], .5f, &color);

    Point c = path[neck].center, end = path[tip].center, d = sub(end, c);
    float norm = length(d);
    if (norm < .01f) return;
    Point wing = scale((Point){-d.y, d.x}, .86f * fminf(12, path[neck].half) / norm);
    Point p[] = {sub(c, wing), add(c, wing), end};
    polygon(p, 3, &color);
}

static unsigned group_index(uint8_t course)
{
    return course == 0 ? STRAIGHT : course <= 3 ? LEFT : RIGHT;
}

static void add_exit(Group *groups, bool *added, unsigned lane, uint8_t course, uint8_t directions)
{
    if (course >= HUD_NAV_COURSES || !(directions & (1u << course))) return;
    unsigned g = group_index(course);
    if (added[g]) return;
    groups[g].paths[groups[g].count++] = (Exit){lane, course};
    added[g] = true;
}

static void collect_exits(const HudData *d, uint8_t course, Group *groups, uint8_t *chosen)
{
    for (unsigned i = 0; i < d->nav_lane_count; ++i) {
        const HudNavLane *lane = &d->nav_lanes[i];
        chosen[i] = UNSELECTED;
        if (lane->hidden || !lane->directions) {
            groups[STRAIGHT].paths[groups[STRAIGHT].count++] = (Exit){i, 0};
            continue;
        }

        bool added[3] = {0};
        add_exit(groups, added, i, lane->primary, lane->directions);
        for (unsigned j = 0; j < lane->course_count; ++j)
            add_exit(groups, added, i, lane->order[j], lane->directions);
        for (uint8_t j = 0; j < HUD_NAV_COURSES; ++j)
            add_exit(groups, added, i, j, lane->directions);

        if (!lane->recommended) continue;
        if (lane->primary < HUD_NAV_COURSES) chosen[i] = group_index(lane->primary);
        else if (course < HUD_NAV_COURSES && (lane->directions & (1u << course))) chosen[i] = group_index(course);
        else if (added[LEFT] + added[STRAIGHT] + added[RIGHT] == 1)
            chosen[i] = added[LEFT] ? LEFT : added[RIGHT] ? RIGHT : STRAIGHT;
        else chosen[i] = APPROACH_ONLY;
    }
}

static float turn_reach(float y, float rise, float cosine)
{
    const float vertical = 218.f / 180.f;
    float reach = rise * vertical * (.28f + .95f * bend);
    if (cosine > .00001f) reach = fminf(reach, (y - rise - 6) * vertical / cosine);
    return reach;
}

static Point turn(float x, float y, float rise, Point shift, float t)
{
    float u = 1 - t, sweep = t * t * (2 - t);
    return (Point){x + shift.x * sweep, y - rise * (1 - u * u * u) + shift.y * sweep};
}

static void paint_path(const Section *path, unsigned n, bool paint, bool approach, bool divider, bool selected)
{
    if (!paint) {
        for (unsigned i = 1; i < n; ++i) band_segment(path[i - 1], path[i], 1, NULL);
        return;
    }
    if (divider) dashes(path, n, approach);
    if (!selected) return;
    if (approach) {
        lv_color_t color = lv_color_white();
        for (unsigned i = 1; i < n; ++i) band_segment(path[i - 1], path[i], .5f, &color);
    } else arrow(path, n);
}

static void network(const HudData *d, uint8_t course, bool paint)
{
    Group groups[3] = {0};
    uint8_t chosen[HUD_NAV_MAX_LANES];
    collect_exits(d, course, groups, chosen);
    unsigned count = d->nav_lane_count;
    float junction = groups[LEFT].count || groups[RIGHT].count ? .47f + .13f * bend : .56f;
    Section path[EXIT_POINTS];

    float approach_half[APPROACH_POINTS];
    for (unsigned j = 0; j < APPROACH_POINTS; ++j)
        approach_half[j] = half_width(count, 1 - (1 - junction) * j / (APPROACH_POINTS - 1));
    for (unsigned i = 0; i < count; ++i) {
        for (unsigned j = 0; j < APPROACH_POINTS; ++j) {
            float depth = 1 - (1 - junction) * j / (APPROACH_POINTS - 1);
            float half = approach_half[j];
            path[j] = (Section){{lane_x(i + .5f, count, half), 175 * depth}, {1, 0}, half};
        }
        paint_path(path, APPROACH_POINTS, paint, true, i + 1 < count, chosen[i] != UNSELECTED);
    }

    for (unsigned g = 0; g < 3; ++g) {
        const Group *group = &groups[g];
        if (!group->count) continue;
        float mid = 0;
        for (unsigned i = 0; i < group->count; ++i) mid += group->paths[i].lane + .5f;
        mid /= group->count;
        uint8_t heading = course < HUD_NAV_COURSES && group_index(course) == g
                          ? course : group->paths[group->count / 2].course;
        float angle = radians[heading], cosine = cosf(angle);
        float near = approach_half[APPROACH_POINTS - 1];
        float y0 = junction * 175, x0 = lane_x(mid, count, near), rise = .60f * y0;
        float reach = turn_reach(y0, rise, cosine);
        Point shift = {sinf(angle) * reach, -cosine * reach * (180.f / 218.f)};
        Section axis[EXIT_POINTS];
        float blend[EXIT_POINTS];
        for (unsigned j = 0; j < EXIT_POINTS; ++j) {
            float t = (float)j / (EXIT_POINTS - 1), k = ease(t);
            Point c = g == STRAIGHT ? (Point){x0, y0 * (1 - t)} : turn(x0, y0, rise, shift, t);
            float half = half_width(count, c.y / 175);
            float perspective = lane_x(mid, count, half) - x0;
            c.x += g == STRAIGHT ? perspective : perspective * (1 - k);
            if (g != STRAIGHT)
                half = half * (1 - k) + k * near * (.12f + .88f * powf(1 - t, 1.45f));
            axis[j] = (Section){c, {cosf(angle * k), sinf(angle * k)}, half};
            blend[j] = k;
        }
        for (unsigned rank = 0; rank < group->count; ++rank) {
            unsigned i = group->paths[rank].lane;
            for (unsigned j = 0; j < EXIT_POINTS; ++j) {
                float k = blend[j];
                float offset = 2 * axis[j].half * ((i + .5f - mid) * (1 - k) +
                               (rank + .5f - group->count * .5f) * k);
                path[j] = axis[j];
                path[j].center = add(axis[j].center, scale(axis[j].normal, offset));
            }
            paint_path(path, EXIT_POINTS, paint, false, rank + 1 < group->count, chosen[i] == g);
        }
    }
}

static void single_road(uint8_t course, bool paint)
{
    Section path[EXIT_POINTS];
    float traveled[EXIT_POINTS] = {0};
    float a = radians[course], cosine = cosf(a);
    float reach = turn_reach(175, 105, cosine);
    Point shift = {sinf(a) * reach, -cosine * reach * (180.f / 218.f)};
    for (unsigned i = 0; i < EXIT_POINTS; ++i) {
        float t = (float)i / (EXIT_POINTS - 1);
        Point c = course ? turn(234, 175, 105, shift, t) : (Point){234, 175 - t * (105 - shift.y)};
        path[i].center = c;
        if (i) traveled[i] = traveled[i - 1] + length(sub(c, path[i - 1].center));
    }
    for (unsigned i = 0; i < EXIT_POINTS; ++i) {
        Point tangent = sub(path[i + (i + 1 < EXIT_POINTS)].center, path[i - (i > 0)].center);
        path[i].normal = scale((Point){-tangent.y, tangent.x}, 1 / length(tangent));
        path[i].half = 3 + 39 * powf(1 - traveled[i] / traveled[EXIT_POINTS - 1], course ? 2.35f : 1.24f);
    }
    paint_path(path, EXIT_POINTS, paint, false, false, true);
}

static void cue(Point joint, Point tip, float half, lv_color_t color)
{
    stroke(joint, tip, color);
    Point d = sub(tip, joint);
    float norm = length(d);
    Point base = sub(tip, scale(d, 7 / norm));
    Point wing = scale((Point){-d.y, d.x}, fminf(5, half * .32f) / norm);
    Point p[] = {tip, add(base, wing), sub(base, wing)};
    polygon(p, 3, &color);
}

static void cues(const HudData *d)
{
    static const float offsets[] = {0, -.51f, -.84f, -1, .51f, .84f, 1};
    unsigned count = d->nav_lane_count;
    for (unsigned i = 0; i < count; ++i) {
        const HudNavLane *lane = &d->nav_lanes[i];
        if (lane->hidden || !lane->directions) continue;
        float index = i + .5f;
        lv_color_t primary = lv_color_hex(lane->recommended ? 0xffffff : 0xd4d4d4);
        lv_color_t secondary = lv_color_hex(0xa8a8a8);
        Point joint = {lane_x(index, count, half_width(count, 142.f / 175)), 142};
        Point base = {lane_x(index, count, half_width(count, 162.f / 175)), 162};
        stroke(base, joint, lane->primary < HUD_NAV_COURSES ? primary : secondary);
        /* Основной наконечник рисуется последним и остаётся читаемым на общей ножке. */
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (unsigned k = 0; k < HUD_NAV_COURSES; ++k) {
                bool main = k == lane->primary;
                if (!(lane->directions & (1u << k)) || main != (pass == 1)) continue;
                float y = 119 + 7 * fabsf(offsets[k]), half = half_width(count, y / 175);
                Point tip = {lane_x(index, count, half) + half * .68f * offsets[k], y};
                cue(joint, tip, half, main ? primary : secondary);
            }
        }
    }
}

static void color_bed(void)
{
    lv_color_t far = lv_color_hex(0x101923), near = lv_color_hex(0x214e63);
    lv_color_t rim = lv_color_hex(0x749daf);
    for (int y = 0; y < ROAD_H; ++y) {
        lv_color_t bed = lv_color_mix(near, far, y * 255 / (ROAD_H - 1));
        for (int x = 0; x < ROAD_W; ++x) {
            if (!road_pixel(x, y)) continue;
            bool edge = !road_pixel(x - 1, y) || !road_pixel(x + 1, y) ||
                        (!road_pixel(x, y - 1) || (y < ROAD_H - 5 && !road_pixel(x, y + 1)));
            buffer->pixels[y * ROAD_W + x] = edge ? rim : bed;
        }
    }
}

static bool prepare_buffer(void)
{
    if (buffer) return true;
#ifdef ESP_PLATFORM
    buffer = heap_caps_malloc(sizeof *buffer, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) return false;
#else
    static RoadBuffer storage;
    buffer = &storage;
#endif
    image.header.cf = LV_IMG_CF_TRUE_COLOR;
    image.header.w = ROAD_W;
    image.header.h = ROAD_H;
    image.data_size = sizeof buffer->pixels;
    image.data = (const uint8_t *)buffer->pixels;
    return true;
}

const lv_img_dsc_t *hud_nav_road(const HudData *d, bool *changed)
{
    *changed = false;
    uint8_t course = hud_nav_course(d->man_dir);
    switch (d->man_main) {
    case 0x0B: course = 0; break;  /* FollowStreet */
    case 0x0F: course = 4; break;  /* ExitRight */
    case 0x10: course = 1; break;  /* ExitLeft */
    case 0x13: case 0x14:
        if (course == 0 || course == HUD_NAV_NO_COURSE) course = d->man_main == 0x13 ? 4 : 1;
        break;
    case 0x0D: case 0x1C: break;  /* Turn, PrepareTurn */
    default: return NULL;
    }
    unsigned count = d->nav_lane_count;
    if (count > HUD_NAV_MAX_LANES || (!count && course == HUD_NAV_NO_COURSE)) return NULL;

    if (!prepare_buffer()) return NULL;
    size_t bytes = count * sizeof d->nav_lanes[0];
    if (!last_icon && last.main == d->man_main && last.course == course && last.count == count &&
        !memcmp(last.lanes, d->nav_lanes, bytes)) return &image;

    memset(buffer, 0, sizeof *buffer);
    if (count) network(d, course, false);
    else single_road(course, false);
    color_bed();
    if (count) {
        network(d, course, true);
        cues(d);
    } else single_road(course, true);

    /* Приглушаем узкий горизонт, чтобы он не мешал заголовку. */
    for (unsigned y = 0; y < 14; ++y)
        for (unsigned x = 0; x < ROAD_W; ++x)
            buffer->pixels[y * ROAD_W + x] = lv_color_mix(buffer->pixels[y * ROAD_W + x],
                                                         lv_color_black(), 40 + y * 215 / 14);

    last_icon = NULL;
    last.main = d->man_main;
    last.course = course;
    last.count = count;
    memcpy(last.lanes, d->nav_lanes, bytes);
    *changed = true;
    return &image;
}

/* LVGL 8 не масштабирует индексированные изображения. Уменьшаем штатный
   символ в тот же RGB565-буфер, чтобы под заголовком помещались круг и разворот. */
const lv_img_dsc_t *hud_nav_compact_icon(const NavImg *icon, bool *changed)
{
    *changed = false;
    if (!icon || icon->img->header.cf != LV_IMG_CF_INDEXED_4BIT || !prepare_buffer()) return NULL;
    if (last_icon == icon) return &image;

    const lv_img_dsc_t *src = icon->img;
    lv_color_t palette[16];
    for (unsigned i = 0; i < 16; ++i) {
        const uint8_t *bgra = src->data + 4 * i;
        /* У штатных стрелок насыщенный синий, у полотна и разметки — серые оттенки. */
        bool route = bgra[0] >= bgra[1] + 24 && bgra[1] >= bgra[2] + 22;
        lv_color_t color = route ? lv_color_white() : lv_color_make(bgra[2], bgra[1], bgra[0]);
        palette[i] = lv_color_mix(color, lv_color_black(), bgra[3]);
    }
    memset(buffer->pixels, 0, sizeof buffer->pixels);
    const int width = NAV_AREA_W * ROAD_H / NAV_AREA_H;
    for (int y = 0; y < ROAD_H; ++y) {
        int sy = (2 * y + 1) * NAV_AREA_H / (2 * ROAD_H) - icon->y;
        if (sy < 0 || sy >= src->header.h) continue;
        for (int x = 0; x < width; ++x) {
            int sx = (2 * x + 1) * NAV_AREA_W / (2 * width) - icon->x;
            if (sx < 0 || sx >= src->header.w) continue;
            unsigned index = lv_img_buf_get_px_color(src, sx, sy, lv_color_black()).full;
            buffer->pixels[y * ROAD_W + (ROAD_W - width) / 2 + x] = palette[index];
        }
    }
    last_icon = icon;
    *changed = true;
    return &image;
}
