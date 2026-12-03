/*
 * 寻仙原生模型查看器：替身 gcchat 插件，不登录就能在游戏引擎里载入、摆放、播放任意角色模型。
 *
 * 原理（地址都是 SHA-256 59e50674… 这个版本的 tty3d.exe）：
 *   - 客户端按 client2_cfg.txt 的 PlugIn 配置加载 gcchat.so。本 DLL 顶替它，
 *     3 个导出用 .def 转发给改名后的原插件 gcchat_real.dll。
 *   - 主循环只在 0x479f64 处通过 IAT（0x6ad8ec）调用一次 pge::Engine::Tick。
 *     把这个 IAT 槽换成 hook_tick，每帧先执行排队的命令，再调用原 Tick。引擎不是线程安全的，
 *     所有引擎调用都在这里、也就是游戏主线程里做。
 *   - 后台线程在 127.0.0.1:47810 上收文本命令（一行一条），交给主线程执行，再把结果发回去。
 *   - 建模型的步骤照抄游戏自己的 0x412810 / 0x413e39：
 *       SceneQTreeManager::CreateCharacter(名字, 0, 1)
 *       CharacterCtrl 虚表 +0x20 = CreateModel(cha_pic 第 2 列路径, true, 0, 0, 0)
 *       InitPos / SetTargetAngle，(ctrl+0x70) 是 StaticObjCtrl：SetScaling、AddEquipItemFrmString
 *       AddAnimation(动作名, 1.0, 循环, 0, 0, 1.0, 1.0, false, 7)
 *   - 引擎函数都从 pge_core.dll 按修饰名取地址；std::string 用 msvcp71.dll 自己导出的构造、析构，
 *     保证和引擎用同一套 VC7.1 内存布局和同一个堆。
 */

#include <winsock2.h>
#include <windows.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>

#define DEFAULT_PORT   47810
#define IAT_TICK       0x006AD8ECu   /* tty3d.exe 里 Engine::Tick 的 IAT 槽 */
#define MAX_MODELS     64
#define REPLY_MAX      16384

/* ---------- 日志 ---------- */

static FILE *g_log;

static void log_line(const char *fmt, ...)
{
    va_list ap;
    SYSTEMTIME t;
    if (!g_log) return;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond);
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

/* ---------- VC7.1 std::string（28 字节：分配器 4 + 缓冲区/指针 16 + 长度 4 + 容量 4） ---------- */

typedef struct { uint8_t raw[32]; } vc_string;   /* 多留 4 字节 */

typedef void *(__thiscall *fn_str_ctor)(vc_string *self, const char *s);
typedef void (__thiscall *fn_str_dtor)(vc_string *self);
typedef void *(__cdecl *fn_new)(size_t n);

static fn_str_ctor p_str_ctor;
static fn_str_dtor p_str_dtor;
static fn_new p_new;

static const char *vc_cstr(const uint8_t *s)
{
    uint32_t cap = *(const uint32_t *)(s + 24);
    return cap >= 16 ? *(const char *const *)(s + 4) : (const char *)(s + 4);
}

/* ---------- 引擎函数 ---------- */

typedef struct { float x, y, z; } vec3;

typedef void *(__cdecl *fn_get_scene)(void);
typedef void *(__thiscall *fn_create_cha)(void *scene, vc_string *name, int a, int b);
typedef void (__thiscall *fn_destroy_cha)(void *scene, vc_string *name);
typedef void *(__thiscall *fn_get_cur_cam)(void *scene);
typedef const vec3 *(__thiscall *fn_cam_vec)(void *cam);
typedef float (__thiscall *fn_terrain_h)(void *scene, float x, float y, float z);
typedef char (__thiscall *fn_create_model)(void *ctrl, vc_string *path, int sync, int a, int b, int c);
typedef void (__thiscall *fn_init_pos)(void *ctrl, const vec3 *pos);
typedef const vec3 *(__thiscall *fn_get_pos)(void *ctrl);
typedef void (__thiscall *fn_set_angle)(void *ctrl, int angle, int speed);
typedef void (__thiscall *fn_set_scaling)(void *obj, float s, int mode);
typedef char (__thiscall *fn_add_equip)(void *obj, vc_string *s);
typedef void (__thiscall *fn_cls_equip)(void *obj);
typedef char (__thiscall *fn_add_anim)(void *ctrl, vc_string *name, float speed, int loop,
                                       float a, float b, float c, float d, int e, int lock);
typedef void (__thiscall *fn_del_all_anim)(void *ctrl, int now, float blend);
typedef void (__thiscall *fn_get_all_anim)(void *ctrl, void *set);
typedef void (__thiscall *fn_tick)(void *engine);
typedef void (__cdecl *fn_cam_msg_v)(void *cam, int type, const vec3 *v);
typedef void (__cdecl *fn_cam_msg_f)(void *cam, int type, float f);
typedef void (__thiscall *fn_set_astro)(void *scene, uint16_t a, uint16_t b);
typedef void (__thiscall *fn_get_astro)(void *scene, uint16_t *a, uint16_t *b);
typedef void (__thiscall *fn_set_bright)(void *scene, float v);
typedef void (__thiscall *fn_begin_bright)(void *scene, float v, int ms);
typedef void (__thiscall *fn_set_dark)(void *scene, int on, int a, int b);
typedef void *(__thiscall *fn_get_camera)(void *scene);
typedef const float *(__thiscall *fn_cam_matrix)(void *cam);
typedef float (__thiscall *fn_get_height)(void *obj);
typedef char (__thiscall *fn_get_ray)(void *scene, int x, int y, vec3 *orig, vec3 *dir);

static fn_get_scene    p_get_scene;
static fn_get_ray      p_get_ray;
static fn_get_camera   p_get_camera;
static fn_cam_matrix   p_cam_final;
static fn_get_height   p_get_height;
static fn_create_cha   p_create_cha;
static fn_destroy_cha  p_destroy_cha;
static fn_get_cur_cam  p_get_cur_cam;
static fn_cam_vec      p_cam_target, p_cam_eye;
static fn_terrain_h    p_terrain_h;
static fn_init_pos     p_init_pos;
static fn_get_pos      p_get_pos;
static fn_set_angle    p_set_angle;
static fn_set_scaling  p_set_scaling;
static fn_add_equip    p_add_equip;
static fn_cls_equip    p_cls_equip;
static fn_add_anim     p_add_anim;
static fn_del_all_anim p_del_all_anim;
static fn_get_all_anim p_get_all_anim;
static fn_tick         p_orig_tick;
static fn_cam_msg_v    p_cam_msg_v;
static fn_cam_msg_f    p_cam_msg_f;
static fn_set_astro    p_set_astro;
static fn_get_astro    p_get_astro;
static fn_set_bright   p_set_bright;
static fn_begin_bright p_begin_bright;
static fn_set_dark     p_set_dark;

#define STR_T "?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@"

static int resolve(void)
{
    HMODULE core = GetModuleHandleA("pge_core.dll");
    HMODULE cpp = GetModuleHandleA("msvcp71.dll");
    HMODULE crt = GetModuleHandleA("msvcr71.dll");
    int missing = 0;
    if (!core || !cpp || !crt) {
        log_line("找不到模块：pge_core=%p msvcp71=%p msvcr71=%p", core, cpp, crt);
        return 0;
    }
#define GET(var, mod, name) do { \
        *(FARPROC *)&(var) = GetProcAddress(mod, name); \
        if (!(var)) { log_line("缺少导出：%s", name); missing++; } } while (0)
    GET(p_str_ctor, cpp, "??0" STR_T "QAE@PBD@Z");
    GET(p_str_dtor, cpp, "??1" STR_T "QAE@XZ");
    GET(p_new, crt, "??2@YAPAXI@Z");
    GET(p_get_scene, core, "?GetScene@pge@@YAPAVSceneQTreeManager@1@XZ");
    GET(p_create_cha, core, "?CreateCharacter@SceneQTreeManager@pge@@QAEPAVCharacterCtrl@2@ABV" STR_T "HH@Z");
    GET(p_destroy_cha, core, "?DestroyCharacter@SceneQTreeManager@pge@@QAEXABV" STR_T "@Z");
    GET(p_get_cur_cam, core, "?GetCurrCtrlCam@SceneQTreeManager@pge@@QAEPAVCCtrlCameraBase@2@XZ");
    GET(p_cam_target, core, "?GetTarget@CCtrlCameraBase@pge@@QAEABUD3DXVECTOR3@@XZ");
    GET(p_cam_eye, core, "?GetEye@CCtrlCameraBase@pge@@QAEABUD3DXVECTOR3@@XZ");
    GET(p_terrain_h, core, "?GetTerrainHeight2@SceneQTreeManager@pge@@QAEMMMM@Z");
    GET(p_init_pos, core, "?InitPos@CharacterCtrl@pge@@QAEXABUD3DXVECTOR3@@@Z");
    GET(p_get_pos, core, "?GetPos@CharacterCtrl@pge@@QAEABUD3DXVECTOR3@@XZ");
    GET(p_set_angle, core, "?SetTargetAngle@MovableObject@areamanager@@QAEXHH@Z");
    GET(p_set_scaling, core, "?SetScaling@StaticObjCtrl@pge@@QAEXMH@Z");
    GET(p_add_equip, core, "?AddEquipItemFrmString@StaticObjCtrl@pge@@QAE_NABV" STR_T "@Z");
    GET(p_cls_equip, core, "?ClsAllEquipItem@StaticObjCtrl@pge@@QAEXXZ");
    GET(p_add_anim, core, "?AddAnimation@CharacterCtrl@pge@@QAE_NABV" STR_T "M_NMMMM1H@Z");
    GET(p_del_all_anim, core, "?DelAllAnimation@CharacterCtrl@pge@@UAEX_NM@Z");
    GET(p_get_all_anim, core,
        "?GetAllAnimationName@CharacterCtrl@pge@@QAEXAAV?$set@V" STR_T
        "U?$less@V" STR_T "@2@V?$allocator@V" STR_T "@2@@std@@@Z");
    GET(p_cam_msg_v, core,
        "?AddCamMsg@pge@@YAXPAVCCtrlCameraBase@1@W4eCAMERA_MSG_TYPE@1@ABUD3DXVECTOR3@@@Z");
    GET(p_cam_msg_f, core, "?AddCamMsg@pge@@YAXPAVCCtrlCameraBase@1@W4eCAMERA_MSG_TYPE@1@M@Z");
    GET(p_set_astro, core, "?SetAstro@SceneQTreeManager@pge@@QAEXGG@Z");
    GET(p_get_astro, core, "?GetAstro@SceneQTreeManager@pge@@QAEXAAG0@Z");
    GET(p_set_bright, core, "?SetBrightness@SceneQTreeManager@pge@@QAEXM@Z");
    GET(p_begin_bright, core, "?BeginBrightness@SceneQTreeManager@pge@@QAEXMH@Z");
    GET(p_get_camera, core, "?GetCamera@SceneQTreeManager@pge@@QAEPAVPGECamera@@XZ");
    /* PGECamera 在 PGE_Device.dll 里；找不到只是不显示“当前选中”，不影响其他功能 */
    p_cam_final = (fn_cam_matrix)GetProcAddress(GetModuleHandleA("PGE_Device.dll"), "?GetFinalMatrix@PGECamera@@QAEABUD3DXMATRIX@@XZ");
    GET(p_get_height, core, "?GetHeight@StaticObjCtrl@pge@@QAEMXZ");
    GET(p_get_ray, core, "?GetRay@SceneQTreeManager@pge@@QAE_NHHAAUD3DXVECTOR3@@0@Z");
    GET(p_set_dark, core, "?SetDark@SceneQTreeManager@pge@@QAEX_NHH@Z");
#undef GET
    return missing == 0;
}

/* ---------- 已建的模型 ---------- */

typedef struct {
    int used;
    char name[32];
    char path[260];
    void *ctrl;
    int cha;          /* 角色表编号（游戏内面板添加的），其他 -1 */
    int angle;        /* 当前朝向（度），菜单左转右转用 */
    float scale;      /* 当前缩放，菜单放大缩小、点选判定用 */
    int walking;      /* 正在走向 dest */
    int type;         /* 3 = 主角类，身体全靠装备拼 */
    int equips;       /* 成功装上的装备件数 */
    vec3 dest;
    /* 当前在播的动画和计时（网页的进度条用；切换模型再切回来时靠它显示在播哪个，见 apos） */
    char ap_name[64];
    float ap_speed, ap_off;   /* 速度；起点（秒，跳帧后不是 0） */
    int ap_loop;
    long ap_base;             /* 起点时的 g_logic_calls */
} model_t;

static model_t g_models[MAX_MODELS];
static int g_cur = -1;
static int g_next_id = 1;

static void *obj_of(void *ctrl) { return (uint8_t *)ctrl + 0x70; }

/* ---------- 命令队列：网络线程放进来，主线程执行 ---------- */

static CRITICAL_SECTION g_lock;
static HANDLE g_done;
static char g_cmd[1024];
static volatile LONG g_has_cmd;
static char g_reply[REPLY_MAX];
static int g_reply_len;

static void reply(const char *fmt, ...)
{
    va_list ap;
    int n;
    if (g_reply_len >= REPLY_MAX - 1) return;
    va_start(ap, fmt);
    n = vsnprintf(g_reply + g_reply_len, REPLY_MAX - g_reply_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_reply_len += n;
    if (g_reply_len > REPLY_MAX - 1) g_reply_len = REPLY_MAX - 1;
}

static int find_free(void)
{
    int i;
    for (i = 0; i < MAX_MODELS; i++) if (!g_models[i].used) return i;
    return -1;
}

static int cam_target(void *scene, vec3 *out)
{
    void *cam = p_get_cur_cam(scene);
    if (!cam) return 0;
    *out = *p_cam_target(cam);
    return 1;
}

/* 模型的大致高度：引擎给的模型高度，没有就按缩放估 */
static float model_height(const model_t *m)
{
    float s = m->scale > 0 ? m->scale : 1.0f;
    float h = p_get_height ? p_get_height(obj_of(m->ctrl)) : 0;   /* 不含缩放 */
    if (!(h > 0.2f && h < 100.0f)) return 2.2f * s;
    return h * s;
}

static float model_radius(const model_t *m)
{
    float r = 0.35f * model_height(m);
    return r < 0.5f ? 0.5f : r;
}

/* 新模型的位置如果离已有模型太近，就在周围一圈圈找空位（先找视角右边），高度贴地 */
static void free_spot(void *scene, vec3 *pos, float scale, int self)
{
    void *cam = p_get_cur_cam(scene);
    float rx = 1, rz = 0, mine = 0.8f * (scale > 0 ? scale : 1.0f);
    int ring, k, i;
    if (mine < 0.5f) mine = 0.5f;
    if (cam) {   /* 视角右方向 = 视线方向转 90 度 */
        const vec3 *t = p_cam_target(cam), *e = p_cam_eye(cam);
        float fx = t->x - e->x, fz = t->z - e->z, l = sqrtf(fx * fx + fz * fz);
        if (l > 1e-4f) { rx = fz / l; rz = -fx / l; }
    }
    for (ring = 0; ring <= 6; ring++) {
        for (k = 0; k < (ring ? 8 : 1); k++) {
            /* 角度顺序：右、左、右后、左后、右前、左前、后、前 */
            static const float order[8] = {0, 180, 45, 135, -45, -135, 90, -90};
            float a = order[k] * 3.14159265f / 180.0f, dist = ring * 1.6f * mine * 1.4f;
            float cx = pos->x + (rx * cosf(a) - rz * sinf(a)) * dist;
            float cz = pos->z + (rz * cosf(a) + rx * sinf(a)) * dist;
            int ok = 1;
            for (i = 0; i < MAX_MODELS && ok; i++) {
                const vec3 *q;
                float dx, dz, need;
                if (!g_models[i].used || i == self) continue;
                q = p_get_pos(g_models[i].ctrl);
                dx = q->x - cx; dz = q->z - cz;
                need = model_radius(&g_models[i]) + mine;
                if (dx * dx + dz * dz < need * need) ok = 0;
            }
            if (ok) {
                if (ring) {
                    pos->x = cx; pos->z = cz;
                    pos->y = p_terrain_h(scene, cx, pos->y + 5.0f, cz);
                }
                return;
            }
        }
    }
}

static model_t *current(void)
{
    if (g_cur < 0 || !g_models[g_cur].used) {
        reply("ERR 还没有选中的模型，先 spawn\n");
        return NULL;
    }
    return &g_models[g_cur];
}

/* 把 a*b*c 拆开，逐个 AddEquipItemFrmString */
static int apply_equips(void *ctrl, const char *list)
{
    int n = 0;
    char buf[512];
    char *tok, *save = NULL;
    snprintf(buf, sizeof buf, "%s", list);
    for (tok = strtok_r(buf, "*", &save); tok; tok = strtok_r(NULL, "*", &save)) {
        vc_string s;
        char ok;
        p_str_ctor(&s, tok);
        ok = p_add_equip(obj_of(ctrl), &s);
        p_str_dtor(&s);
        reply("  装备 %s：%s\n", tok, ok ? "成功" : "失败");
        n += ok != 0;
    }
    return n;
}

/* 中序遍历引擎填好的 std::set<std::string>：节点 left/parent/right、值在 +0xc、isnil 在 +0x29 */
static void walk_set(const uint8_t *node, int depth)
{
    if (!node || node[0x29] || depth > 64) return;
    walk_set(*(const uint8_t *const *)node, depth + 1);
    reply("%s\n", vc_cstr(node + 0xc));
    walk_set(*(const uint8_t *const *)(node + 8), depth + 1);
}

/* 在引擎填好的动作名集合里找第一个以 prefix 开头的名字 */
static const char *find_in_set(const uint8_t *node, const char *prefix, int depth)
{
    const char *r;
    if (!node || node[0x29] || depth > 64) return NULL;
    if ((r = find_in_set(*(const uint8_t *const *)node, prefix, depth + 1)) != NULL) return r;
    if (!strncmp(vc_cstr(node + 0xc), prefix, strlen(prefix))) return vc_cstr(node + 0xc);
    return find_in_set(*(const uint8_t *const *)(node + 8), prefix, depth + 1);
}

static uint8_t *anim_set(model_t *m)
{
    uint32_t set[4] = {0};
    uint8_t *head = (uint8_t *)p_new(0x2c);
    memset(head, 0, 0x2c);
    *(uint8_t **)(head + 0) = head;
    *(uint8_t **)(head + 4) = head;
    *(uint8_t **)(head + 8) = head;
    head[0x28] = 1;
    head[0x29] = 1;
    set[1] = (uint32_t)(uintptr_t)head;
    p_get_all_anim(m->ctrl, set);
    return head;   /* 根节点在 head+4；节点归 msvcr71 的堆，不释放 */
}

/* 停止动作：DelAllAnimation 会在 StaticObjCtrl 里崩溃（动作链表为空时），游戏自己也不直接调它。
 * 改成循环播放待机动作：休息 xx、攻击休息 gjxx、stand，都没有就播第一个动作。 */
static void cmd_stop(model_t *m)
{
    static const char *const prefixes[] = {"xx01", "xx", "gjxx", "stand", ""};   /* zl 是走路，不能当待机 */
    uint8_t *head = anim_set(m);
    const char *name = NULL;
    size_t i;
    for (i = 0; i < sizeof prefixes / sizeof prefixes[0] && !name; i++)
        name = find_in_set(*(uint8_t **)(head + 4), prefixes[i], 0);
    if (!name) { reply("ERR 这个模型没有动作\n"); return; }
    {
        vc_string a;
        char ok;
        p_str_ctor(&a, name);
        ok = p_add_anim(m->ctrl, &a, 1.0f, 1, 0.0f, 0.0f, 1.0f, 1.0f, 0, 7);
        p_str_dtor(&a);
        if (ok) m->ap_name[0] = 0;   /* 待机不算“选了动画” */
        reply(ok ? "OK 改播待机动作 %s\n" : "ERR 播放 %s 失败\n", name);
    }
}

static void cmd_anims(model_t *m)
{
    uint32_t set[4] = {0};
    uint8_t *head = (uint8_t *)p_new(0x2c);
    memset(head, 0, 0x2c);
    *(uint8_t **)(head + 0) = head;
    *(uint8_t **)(head + 4) = head;
    *(uint8_t **)(head + 8) = head;
    head[0x28] = 1;   /* 黑 */
    head[0x29] = 1;   /* isnil */
    set[1] = (uint32_t)(uintptr_t)head;
    p_get_all_anim(m->ctrl, set);
    reply("OK %u 个动作\n", set[2]);
    walk_set(*(uint8_t **)(head + 4), 0);
    /* 节点归 msvcr71 的堆，这里不释放，只是很小的泄漏 */
}

/* ---------- 录像播放器（tty3d.exe 内部，不是导出函数） ----------
 * G_GetFilmPlayer() 就是读全局指针 0x798450；CFilmPlayer::SwitchOp(bool) 在 0x4a1810，
 * false = 暂停，true = 继续（界面脚本 film_main.h 的暂停 / 播放按钮也是调它）。 */
#define FILM_PLAYER_PTR 0x00798450u
#define FILM_SWITCH_OP  0x004A1810u
typedef char (__thiscall *fn_switch_op)(void *player, int play);
static const uint8_t kSwitchOpExpected[6] = {0x56, 0x8b, 0xf1, 0x8b, 0x46, 0x34};
static int g_film_paused;
static int g_ap_done, g_ap_ready;

static int film_switch(int play)
{
    void *player = *(void **)(uintptr_t)FILM_PLAYER_PTR;
    if (!player) { reply("  没有录像播放器\n"); return 0; }
    if (memcmp((const void *)(uintptr_t)FILM_SWITCH_OP, kSwitchOpExpected, 6) != 0) {
        reply("  SwitchOp 处字节不符，客户端版本不对\n");
        return 0;
    }
    if (!((fn_switch_op)(uintptr_t)FILM_SWITCH_OP)(player, play)) {
        reply("  SwitchOp(%d) 返回 false（没在播放录像？）\n", play);
        return 0;
    }
    g_film_paused = !play;
    return 1;
}

/* ---------- 地图（tty3d.exe 内部函数，照抄 CTTY3DScn::LoadScn 0x4669e0） ----------
 * 0x784f88 是游戏的场景管理器，按地图目录名（resource 里 scn\<名字>\）缓存 SceneQTreeManager：
 *   0x41c6e0 GetOrCreate(名字)          新建 SceneQTreeManager，构造函数会把它设成 pge::GetScene()
 *   0x41b230 Load(名字, x, z, 进度回调, 0, NULL)  读 scn\<名字>\，以 (x, z) 为中心加载地形
 *   0x41be30 Release(名字)              Unloading + delete
 * 0x798200 是渲染器，主循环每帧画它 +4 处的场景：
 *   0x47a1a0 SetScene(场景)             0x47a1d0 CreateCamera(目标点)  建并选中游戏相机 */
#define SCN_MGR        0x00784F88u
#define RENDERER       0x00798200u
#define UI_FLAG        0x0076F870u   /* 主循环 0x479eae：等于 1 才画界面 */
typedef void *(__thiscall *fn_scn_get)(void *mgr, const char *name);
typedef char (__thiscall *fn_scn_load)(void *mgr, const char *name, float x, float z,
                                       void (__cdecl *cb)(int), int ios, void *cfg);
typedef void (__thiscall *fn_scn_release)(void *mgr, const char *name);
typedef void (__thiscall *fn_rnd_scene)(void *rnd, void *scene);
typedef void (__thiscall *fn_rnd_cam)(void *rnd, float x, float y, float z);

static const struct { uint32_t addr; uint8_t bytes[7]; } kMapSig[] = {
    {0x0041C6E0u, {0x6a, 0xff, 0x68, 0xa6, 0x00, 0x69, 0x00}},
    {0x0041B230u, {0x6a, 0xff, 0x68, 0xd0, 0xff, 0x68, 0x00}},
    {0x0041BE30u, {0x6a, 0xff, 0x68, 0x2c, 0x00, 0x69, 0x00}},
    {0x0047A1A0u, {0x8b, 0x44, 0x24, 0x04, 0x85, 0xc0, 0x56}},
    {0x0047A1D0u, {0x6a, 0xff, 0x68, 0x71, 0x2b, 0x69, 0x00}},
    {0x00479FF0u, {0x83, 0xec, 0x30, 0x56, 0x8b, 0x35, 0x1c}},   /* 载入中单独画一帧界面 */
};
static char g_map[64];        /* 本插件载入的地图名，空 = 没有 */
static void *g_map_scene;
static int g_load_pct = -1;
/* 游戏只给自己的场景每帧调 SceneQTreeManager::Logic（虚表 +0x14），它推进时间、更新天光和天空。
 * 不调的话场景停在 0:00 的夜里，非常暗；只调 BaseTerrainAstro::LogicTick 时间会走，但光照不更新。
 * 所以插件载入的地图由钩子每帧替它调整个 Logic。0 = 不调（时间和光照停住）。 */
static int g_logic = 1;
static long g_tick_count;   /* hook_tick 调用次数，调试量帧率用 */
/* 暂停动画：动作每调一次 Logic 前进一帧，所以暂停就是不调（场景时间、走路也一起停）。
 * g_step_once 用于暂停时拖进度条：跳帧后补调一次，让画面按新的帧重画。 */
static int g_anim_paused;
static int g_step_once;
/* 进度条用的“自己记的时钟”：引擎的 GetAnimationCurFrame 对角色永远返回 0，读不到进度。
 * 但动作只在 Logic 被调用时前进（每次 1/30 秒 × 速度），所以数 Logic 调用次数就能算出播放到哪。
 * 暂停时 Logic 不调，时钟自然也停。 */
static long g_logic_calls;

static int g_xui;              /* 0 还不知道，1 面板可用，-1 没装面板或不用（见下面游戏内地图面板） */
static int g_xui_loading;      /* 面板的载入画面开着 */
static void xui_call_int(const char *sig, int v);

/* 地图载入是一次同步调用，期间主循环停住。游戏自己的回调 0x465440 每次进度变化都更新载入界面、
 * 再调 0x479ff0 单独画一帧界面（处理窗口消息、清屏、画界面、Present，不画场景）。这里照做，
 * 让面板的载入画面和进度条在载入中也会动。最多每 50 毫秒画一次。 */
static void __cdecl load_progress(int pct)
{
    static DWORD last;
    DWORD now = GetTickCount();
    g_load_pct = pct;
    if (g_xui != 1 || !g_xui_loading || (pct < 100 && now - last < 50)) return;
    last = now;
    xui_call_int("void XXV_Progress( int )", pct);
    ((void (__thiscall *)(void *))(uintptr_t)0x00479FF0u)((void *)(uintptr_t)RENDERER);
}

/* ---------- 游戏内地图面板（native_ui.py 装进 resource.dpk 的 section:xxviewer） ----------
 * 0x572010 是 tty3d 调客户端脚本（gui/client/script/ui.c）函数的入口，对象在 0x7a1018，
 * 游戏自己用它调 SelectChar、GetLunarDay 等：
 *   bool Call(const char *签名, int 整数参数个数, int *整数参数, void *返回值, int 指针参数个数, void **指针参数)
 * （RecCD(int,int,int,int) 走前一组，SelectChar(SPlayerData *) 走后一组，GetLunarDay 只取返回值）
 * 函数不存在或脚本还没载入时返回 false。ui.c 里的 XXV_* 再用 ui.invoke 转给面板模块 ui_xxviewer。 */
#define CLIENT_SCRIPT  0x007A1018u
#define SCRIPT_CALL    0x00572010u
typedef char (__thiscall *fn_script_call)(void *self, const char *sig, int nint, int *ints, void *ret,
                                          int nptr, void **ptrs);
static const uint8_t kScriptCallSig[7] = {0x8b, 0x41, 0x54, 0x85, 0xc0, 0x75, 0x05};
static int g_xui_list;         /* 面板的地图列表是否打开（打开时不响应 WASD/F，免得和搜索框打字冲突） */
static volatile LONG g_xui_toggle;
static volatile LONG g_tab_next;   /* 按了 Tab：主线程里切到下一个模型 */
static int g_xui_pending = -1;  /* 面板选中、等载入画面画出来后再载入的地图编号 */
static int g_xui_wait;
typedef struct { char name[48]; float x, z; } map_ent;
static map_ent *g_maps;
static int g_nmaps;
static char g_dir[MAX_PATH];   /* 插件所在目录（release\），带结尾的反斜杠 */

static int script_call(const char *sig, int *ret, int nint, int *ints)
{
    static int sig_ok;
    if (!sig_ok) {
        sig_ok = memcmp((const void *)(uintptr_t)SCRIPT_CALL, kScriptCallSig, sizeof kScriptCallSig) ? -1 : 1;
        if (sig_ok < 0) log_line("0x%08X 的字节不对，客户端版本不同，不用游戏内地图面板", SCRIPT_CALL);
    }
    if (sig_ok < 0) return 0;
    return ((fn_script_call)(uintptr_t)SCRIPT_CALL)((void *)(uintptr_t)CLIENT_SCRIPT, sig, nint, ints, ret, 0, NULL) != 0;
}

static void xui_call_int(const char *sig, int v)
{
    if (!strcmp(sig, "void XXV_Loading( int )")) g_xui_loading = 1;
    else if (!strcmp(sig, "void XXV_SetMap( int )")) g_xui_loading = 0;
    if (!script_call(sig, NULL, 1, &v)) log_line("调用 %s 失败", sig);
}

static void load_map_table(void)
{
    char path[MAX_PATH], line[160];
    FILE *f;
    int cap = 0;
    snprintf(path, sizeof path, "%sxxviewer_maps.txt", g_dir);
    if (!(f = fopen(path, "r"))) { log_line("没有 %s，游戏内面板选不了地图", path); return; }
    while (fgets(line, sizeof line, f)) {
        map_ent e;
        if (sscanf(line, "%47s %f %f", e.name, &e.x, &e.z) != 3) continue;
        if (g_nmaps == cap) {
            map_ent *n = realloc(g_maps, (cap = cap ? cap * 2 : 256) * sizeof *n);
            if (!n) break;
            g_maps = n;
        }
        g_maps[g_nmaps++] = e;
    }
    fclose(f);
    log_line("地图表 %d 张", g_nmaps);
}

static int map_index(const char *name)
{
    int i;
    for (i = 0; i < g_nmaps; i++)
        if (!strcmp(g_maps[i].name, name)) return i;
    return -1;
}

static void cmd_loadmap(int argc, char **argv);

/* 每 0.1 秒问一次面板：有没有点了哪张图、列表开着没有 */
static void xui_tick(void)
{
    static DWORD next, first;
    static int misses;
    DWORD now = GetTickCount();
    int r = -1;
    if (g_xui < 0 || now < next) return;
    next = now + 100;
    if (!first) {
        first = now;
        if (strstr(GetCommandLineA(), "-film")) { g_xui = -1; return; }   /* 录像模式里不用 */
    }
    if (!script_call("int XXV_Poll()", &r, 0, NULL) || r < 0) {
        /* 脚本或界面还没载入完，或者 resource.dpk 里没装面板。启动后等 60 秒还不行就放弃 */
        if (g_xui == 0 && now - first > 60000) {
            g_xui = -1;
            log_line("没有游戏内地图面板（resource.dpk 未安装，见 native_ui.py），只能用网页选地图");
        }
        if (g_xui == 1 && ++misses == 50) log_line("地图面板没有响应");
        return;
    }
    misses = 0;
    if (g_xui == 0) {
        g_xui = 1;
        if (!g_maps) load_map_table();
        log_line("游戏内地图面板可用，打开");
        xui_call_int("void XXV_Show( int )", 1);
        if (g_map[0]) xui_call_int("void XXV_SetMap( int )", map_index(g_map));
        else if (map_index("fb_baxian01") >= 0) {
            /* 还没有地图时登录界面藏起来后什么都没有，先载入一张小图（百花瑶池）当背景 */
            r = map_index("fb_baxian01") + 1;
            goto load;
        }
        return;
    }
    g_xui_list = (r >> 16) & 1;
    if (InterlockedExchange(&g_xui_toggle, 0)) xui_call_int("void XXV_Show( int )", 2);
    r &= 0xffff;
load:
    if (r > 0) {
        int i = r - 1;
        if (i >= g_nmaps) { log_line("面板选了第 %d 张图，地图表只有 %d 张", i, g_nmaps); xui_call_int("void XXV_SetMap( int )", -1); return; }
        /* 面板点选时已经显示了载入画面；自动载入时这里补上。等两帧让它画出来再载入 */
        xui_call_int("void XXV_Loading( int )", i);
        g_xui_pending = i;
        g_xui_wait = 2;
    }
}

/* ---------- 游戏内「添加角色」：cha_pic 表，顺序和 release/xxviewer_chars.txt 一致 ---------- */
static void run_command(char *line);
typedef struct { char *path, *scale, *type, *equip; } char_ent;
static char_ent *g_chars;
static int g_nchars;
static char *g_chars_buf;

static void load_char_table(void)
{
    char path[MAX_PATH];
    FILE *f;
    long size;
    char *p;
    int cap = 0;
    snprintf(path, sizeof path, "%sxxviewer_chars.txt", g_dir);
    if (!(f = fopen(path, "rb"))) { log_line("没有 %s，游戏内面板加不了角色", path); return; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_chars_buf = malloc(size + 1);
    if (!g_chars_buf || fread(g_chars_buf, 1, size, f) != (size_t)size) { fclose(f); return; }
    fclose(f);
    g_chars_buf[size] = 0;
    for (p = g_chars_buf; *p; ) {      /* 每行：路径 \t 缩放 \t 类型 \t 装备（可空） */
        char *eol = strchr(p, '\n'), *f1, *f2, *f3;
        if (eol) *eol = 0;
        f1 = strchr(p, '\t'); f2 = f1 ? strchr(f1 + 1, '\t') : NULL; f3 = f2 ? strchr(f2 + 1, '\t') : NULL;
        if (f3) {
            char_ent e;
            *f1 = *f2 = *f3 = 0;
            e.path = p; e.scale = f1 + 1; e.type = f2 + 1; e.equip = f3 + 1;
            if (g_nchars == cap) {
                char_ent *n = realloc(g_chars, (cap = cap ? cap * 2 : 4096) * sizeof *n);
                if (!n) break;
                g_chars = n;
            }
            g_chars[g_nchars++] = e;
        }
        if (!eol) break;
        p = eol + 1;
    }
    log_line("角色表 %d 条", g_nchars);
}

/* 面板点了一行角色：和网页一样，在相机注视点建模型（带表里的缩放、类型和装备） */
static void xui_char_tick(void)
{
    static DWORD next;
    DWORD now = GetTickCount();
    char line[1024];
    int r = 0, i;
    if (g_xui != 1 || now < next) return;
    next = now + 100;
    if (!script_call("int XXV_PollChar()", &r, 0, NULL) || r <= 0) return;
    i = r - 1;
    if (!g_chars) load_char_table();
    if (i >= g_nchars) { log_line("面板选了第 %d 个角色，角色表只有 %d 条", i, g_nchars); xui_call_int("void XXV_CharDone( int )", -1); return; }
    snprintf(line, sizeof line, "spawn %s %s %s%s%s", g_chars[i].path, g_chars[i].scale, g_chars[i].type,
             g_chars[i].equip[0] ? " " : "", g_chars[i].equip);
    log_line("面板：%s", line);
    g_reply_len = 0;
    g_reply[0] = 0;
    run_command(line);
    log_line("面板添加结果：%.200s", g_reply);
    if (!strncmp(g_reply, "OK", 2) && g_cur >= 0) g_models[g_cur].cha = i;
    xui_call_int("void XXV_CharDone( int )", strncmp(g_reply, "OK", 2) ? -1 : i);
}

/* ---------- 点场景里的模型弹菜单 ---------- */

static HWND g_hwnd;                            /* 游戏窗口，窗口过程钩子装上时记下 */
static volatile LONG g_lclick_x, g_lclick_y;   /* 最近一次左键按下的位置（窗口客户区坐标），窗口过程里记 */

/* 用引擎的 GetRay 把屏幕点变成射线，和每个模型的竖直圆柱（脚底起高 2.2×缩放，半径 0.8×缩放）求交，取最近的 */
static int pick_model(int x, int y)
{
    void *scene = p_get_scene();
    vec3 o, d;
    float len, best_t = 1e30f;
    int i, best = -1;
    if (!scene || !p_get_ray || !p_get_ray(scene, x, y, &o, &d)) return -1;
    d.x -= o.x; d.y -= o.y; d.z -= o.z;               /* GetRay 第二个输出是射线远端的点，不是方向 */
    len = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len < 1e-6f) return -1;
    d.x /= len; d.y /= len; d.z /= len;
    for (i = 0; i < MAX_MODELS; i++) {
        const vec3 *p;
        float s, r, h, dx, dz, a, b, c, disc, t1, t2, y1, y2, lo, hi;
        if (!g_models[i].used) continue;
        if (g_models[i].type == 3 && g_models[i].equips == 0) continue;   /* 主角类没装备，看不见，不让它挡住别的模型 */
        p = p_get_pos(g_models[i].ctrl);
        s = g_models[i].scale > 0 ? g_models[i].scale : 1.0f;
        (void)s;
        h = model_height(&g_models[i]);
        r = model_radius(&g_models[i]);
        dx = o.x - p->x; dz = o.z - p->z;
        a = d.x * d.x + d.z * d.z;
        b = 2 * (dx * d.x + dz * d.z);
        c = dx * dx + dz * dz - r * r;
        if (a < 1e-6f) continue;                       /* 竖直向下的射线，不会出现 */
        disc = b * b - 4 * a * c;
        if (disc < 0) continue;
        t1 = (-b - sqrtf(disc)) / (2 * a);
        t2 = (-b + sqrtf(disc)) / (2 * a);
        if (t2 < 0) continue;
        if (t1 < 0) t1 = 0;
        y1 = o.y + t1 * d.y; y2 = o.y + t2 * d.y;
        lo = y1 < y2 ? y1 : y2; hi = y1 < y2 ? y2 : y1;
        if (hi < p->y || lo > p->y + h) continue;      /* 穿过圆柱的那段高度和模型不重叠 */
        {   /* 几个模型都被射线穿过时，取射线离中轴最近（按半径算比例）的，而不是离镜头最近的 */
            float tm = (t1 + t2) / 2, qx = o.x + d.x * tm - p->x, qz = o.z + d.z * tm - p->z;
            float score = sqrtf(qx * qx + qz * qz) / r;
            if (score < best_t) { best_t = score; best = i; }
        }
    }
    return best;
}

/* 二级菜单的动画名：插件留一份，脚本那边只用来显示 */
static char g_anim_names[128][32];
static int g_nanim;

/* 动画名按字母表下标编码给脚本：每字符 6 位，一个整数 5 个字符，63 = 空 */
static void xui_send_anims(void)
{
    static const char alpha[] = "abcdefghijklmnopqrstuvwxyz0123456789_";
    char *line, *save;
    int i;
    g_nanim = 0;
    g_reply_len = 0;
    g_reply[0] = 0;
    run_command("anims");
    if (!strncmp(g_reply, "OK", 2)) {
        line = strtok_s(g_reply, "\n", &save);            /* 第一行是“OK n 个动作” */
        while ((line = strtok_s(NULL, "\n", &save)) && g_nanim < 128) {
            while (*line == ' ') line++;
            if (!*line) continue;
            snprintf(g_anim_names[g_nanim++], 32, "%s", line);
        }
    }
    xui_call_int("void XXV_Anim( int )", -2);
    for (i = 0; i < g_nanim; i++) {
        const char *n = g_anim_names[i];
        size_t len = strlen(n), k;
        for (k = 0; k < len; k += 5) {
            int v = 0, j;
            for (j = 4; j >= 0; j--) {
                int c = 63;
                if (k + j < len) {
                    const char *pos = strchr(alpha, tolower((unsigned char)n[k + j]));
                    c = pos && *pos ? (int)(pos - alpha) : 37;
                }
                v = v * 64 + c;
            }
            xui_call_int("void XXV_Anim( int )", v);
        }
        xui_call_int("void XXV_Anim( int )", -1);
    }
    xui_call_int("void XXV_Anim( int )", -3);
}

/* 点击位置对应的地面点：沿射线往前走，第一次低于地面时二分找交点 */
static int ground_point(int x, int y, vec3 *out)
{
    void *scene = p_get_scene();
    vec3 o, d;
    float len, t, lo = 0, hi = -1;
    int i;
    if (!scene || !p_get_ray || !p_get_ray(scene, x, y, &o, &d)) return 0;
    d.x -= o.x; d.y -= o.y; d.z -= o.z;
    len = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len < 1e-6f) return 0;
    d.x /= len; d.y /= len; d.z /= len;
    for (t = 0.5f; t < 400.0f; t += 0.5f) {
        float px = o.x + d.x * t, py = o.y + d.y * t, pz = o.z + d.z * t;
        if (py <= p_terrain_h(scene, px, 2000.0f, pz)) { hi = t; break; }
        lo = t;
    }
    if (hi < 0) return 0;
    for (i = 0; i < 12; i++) {
        float m = (lo + hi) / 2, px = o.x + d.x * m, py = o.y + d.y * m, pz = o.z + d.z * m;
        if (py <= p_terrain_h(scene, px, 2000.0f, pz)) hi = m; else lo = m;
    }
    out->x = o.x + d.x * hi;
    out->z = o.z + d.z * hi;
    out->y = p_terrain_h(g_map_scene ? g_map_scene : scene, out->x, 2000.0f, out->z);
    return 1;
}

/* 朝向：SetTargetAngle 的 0 度是 (0,0,-1)，绕 Y 轴转；直接把目标方向抄成当前方向（见 rot） */
static void face_dir(model_t *m, float dx, float dz)
{
    int a = (int)lroundf(atan2f(-dx, -dz) * 180.0f / 3.14159265f);
    m->angle = ((a % 360) + 360) % 360;
    p_set_angle(m->ctrl, m->angle, 30);
    memcpy((uint8_t *)m->ctrl + 0x3c, (uint8_t *)m->ctrl + 0x64, sizeof(vec3));
}

static int play_first(model_t *m, const char *const *names, int n, int loop)
{
    uint8_t *head = anim_set(m);
    int i;
    for (i = 0; i < n; i++) {
        const char *name = find_in_set(*(uint8_t **)(head + 4), names[i], 0);
        if (name) {
            vc_string a;
            char ok;
            p_str_ctor(&a, name);
            ok = p_add_anim(m->ctrl, &a, 1.0f, loop, 0.0f, 0.0f, 1.0f, 1.0f, 0, 7);
            p_str_dtor(&a);
            if (ok) { log_line("  播放 %s", name); return 1; }
        }
    }
    return 0;
}

/* 让模型走向 dest：优先 zl01（走路），没有就用别的走路、跑步动作 */
static void start_walk(model_t *m, const vec3 *dest)
{
    static const char *const walk[] = {"zl01", "zl", "pb01", "pb"};
    const vec3 *p = p_get_pos(m->ctrl);
    float dx = dest->x - p->x, dz = dest->z - p->z;
    if (dx * dx + dz * dz < 0.04f) return;
    m->dest = *dest;
    face_dir(m, dx, dz);
    if (!m->walking) play_first(m, walk, 4, 1);
    m->walking = 1;
}

/* 每个逻辑帧（1/30 秒）走一步，贴地；到了就回到待机 */
static void walk_step(void *scene)
{
    const float step = 2.5f / 30.0f;   /* 每秒 2.5 个单位，和 zl01 的步子差不多 */
    int i;
    for (i = 0; i < MAX_MODELS; i++) {
        model_t *m = &g_models[i];
        const vec3 *p;
        vec3 np;
        float dx, dz, dist;
        if (!m->used || !m->walking) continue;
        p = p_get_pos(m->ctrl);
        dx = m->dest.x - p->x; dz = m->dest.z - p->z;
        dist = sqrtf(dx * dx + dz * dz);
        if (dist <= step) {
            np = m->dest;
            p_init_pos(m->ctrl, &np);
            m->walking = 0;
            g_reply_len = 0;
            cmd_stop(m);
            continue;
        }
        np.x = p->x + dx / dist * step;
        np.z = p->z + dz / dist * step;
        np.y = p_terrain_h(scene, np.x, p->y + 3.0f, np.z);
        p_init_pos(m->ctrl, &np);
    }
}

/* 选中模型的头顶投影到屏幕，交给面板摆“当前选中”；看不见时隐藏 */
static void xui_head_tick(void)
{
    static int last = -2;
    int v = -1;
    void *scene = p_get_scene();
    if (g_xui != 1) return;
    if (scene && scene == g_map_scene && g_cur >= 0 && g_models[g_cur].used && p_get_camera && p_cam_final && g_hwnd) {
        void *cam = p_get_camera(scene);
        const float *M = cam ? p_cam_final(cam) : NULL;
        const vec3 *p = p_get_pos(g_models[g_cur].ctrl);
        RECT rc;
        if (M && GetClientRect(g_hwnd, &rc)) {
            float x = p->x, y = p->y + model_height(&g_models[g_cur]) + 0.2f, z = p->z;
            float cx = x * M[0] + y * M[4] + z * M[8] + M[12];
            float cy = x * M[1] + y * M[5] + z * M[9] + M[13];
            float cw = x * M[3] + y * M[7] + z * M[11] + M[15];
            if (cw > 0.01f) {
                int sx = (int)((cx / cw + 1) * 0.5f * rc.right);
                int sy = (int)((1 - cy / cw) * 0.5f * rc.bottom);
                /* 界面坐标和窗口像素不是一比一（界面按 768 高缩放），所以传相对位置（0～32767），脚本按界面尺寸换算 */
                if (sx >= 0 && sy >= 0 && sx < rc.right && sy < rc.bottom)
                    v = (int)((long long)sx * 32768 / rc.right) * 65536 + (int)((long long)sy * 32768 / rc.bottom);
            }
        }
    }
    if (v != last) {
        last = v;
        xui_call_int("void XXV_Head( int )", v);
    }
}

static void xui_menu_tick(void)
{
    static DWORD next;
    DWORD now = GetTickCount();
    char line[64];
    int r = 0, slot, act;
    model_t *m;
    if (g_xui != 1 || now < next) return;
    next = now + 100;
    if (!script_call("int XXV_PollMenu()", &r, 0, NULL) || r <= 0) return;
    if (r == 2) return;                                /* 这一下只是收起菜单 */
    if (r == 1) {                                      /* 点在场景上 */
        int x = g_lclick_x, y = g_lclick_y;
        vec3 g;
        slot = pick_model(x, y);
        log_line("点选 (%d,%d)：%s", x, y, slot >= 0 ? g_models[slot].name : "没点中模型");
        if (slot >= 0) {
            g_cur = slot;
            xui_call_int("void XXV_Menu( int )", slot * 65536 + g_models[slot].cha + 1);
        } else if (g_cur >= 0 && g_models[g_cur].used && ground_point(x, y, &g)) {
            log_line("  %s 走向 %.2f %.2f %.2f", g_models[g_cur].name, g.x, g.y, g.z);
            start_walk(&g_models[g_cur], &g);
        }
        return;
    }
    act = r >> 16; slot = r & 0xffff;
    if (slot >= MAX_MODELS || !g_models[slot].used) { xui_call_int("void XXV_Menu( int )", -1); return; }
    m = &g_models[slot];
    g_cur = slot;
    switch (act) {
    case 1: snprintf(line, sizeof line, "del"); break;
    case 2: snprintf(line, sizeof line, "rot %d", m->angle - 45); break;
    case 3: snprintf(line, sizeof line, "rot %d", m->angle + 45); break;
    case 4: snprintf(line, sizeof line, "scale %.3f", m->scale * 1.25f); break;
    case 5: snprintf(line, sizeof line, "scale %.3f", m->scale / 1.25f); break;
    case 6: snprintf(line, sizeof line, "here"); break;
    case 7: log_line("菜单：%s 读取动画", m->name); xui_send_anims(); log_line("  %d 个动画", g_nanim); return;
    case 8: snprintf(line, sizeof line, "stop"); break;
    default:
        if (act < 100 || act - 100 >= g_nanim) return;
        snprintf(line, sizeof line, "anim %s 1 1", g_anim_names[act - 100]);
        break;
    }
    m->walking = 0;
    log_line("菜单：%s %s", m->name, line);
    g_reply_len = 0;
    g_reply[0] = 0;
    run_command(line);
}

/* 每帧调：到点就真正载入面板选中的地图（载入是一次同步调用，期间画面停住，停在载入画面上） */
static void xui_pending_tick(void)
{
    char xs[32], zs[32], *av[4];
    int i = g_xui_pending;
    if (i < 0 || --g_xui_wait > 0) return;
    g_xui_pending = -1;
    snprintf(xs, sizeof xs, "%.1f", g_maps[i].x);
    snprintf(zs, sizeof zs, "%.1f", g_maps[i].z);
    av[0] = "loadmap"; av[1] = g_maps[i].name; av[2] = xs; av[3] = zs;
    log_line("面板：载入 %s", g_maps[i].name);
    g_reply_len = 0;
    g_reply[0] = 0;
    cmd_loadmap(4, av);            /* 成功时 cmd_loadmap 自己会通知面板（同时收起载入画面） */
    log_line("面板载入结果：%.200s", g_reply);
    if (strncmp(g_reply, "OK", 2)) xui_call_int("void XXV_SetMap( int )", -1);
}

/* 网页发来的 loadmap：有面板时先显示载入画面，等两帧再执行。返回 1 = 这帧先不执行 */
static int xui_defer_command(const char *cmd)
{
    static int wait;
    char name[64];
    if (g_xui != 1 || strncmp(cmd, "loadmap ", 8)) { wait = 0; return 0; }
    if (wait == 0) {
        if (sscanf(cmd + 8, "%63s", name) != 1) return 0;
        xui_call_int("void XXV_Loading( int )", map_index(name));
        wait = 3;
    }
    if (--wait > 0) return 1;
    return 0;
}

static int map_sig_ok(void)
{
    size_t i;
    for (i = 0; i < sizeof kMapSig / sizeof kMapSig[0]; i++)
        if (memcmp((const void *)(uintptr_t)kMapSig[i].addr, kMapSig[i].bytes, 7) != 0) {
            reply("ERR 0x%08X 处字节不符，客户端版本不对\n", kMapSig[i].addr);
            return 0;
        }
    return 1;
}

static void forget_models(void *scene)
{
    int i;
    for (i = 0; i < MAX_MODELS; i++) if (g_models[i].used) {
        if (scene) {
            vc_string n;
            p_str_ctor(&n, g_models[i].name);
            p_destroy_cha(scene, &n);
            p_str_dtor(&n);
        }
        g_models[i].used = 0;
    }
    g_cur = -1;
}

static void unload_map(void)
{
    if (!g_map[0]) return;
    forget_models(p_get_scene());
    ((fn_rnd_scene)(uintptr_t)0x0047A1A0u)((void *)(uintptr_t)RENDERER, NULL);
    log_line("Release %s", g_map);
    ((fn_scn_release)(uintptr_t)0x0041BE30u)((void *)(uintptr_t)SCN_MGR, g_map);
    g_map[0] = 0;
    g_map_scene = NULL;
}

/* 相机（CCtrlCameraBase::MsgAssay 的消息类型）：0 注视点；2 距离（夹在 +0xc~+0x10 之间，
 * 游戏建相机时设成 0~15，存在 +0xa0）；5 俯仰、7 水平角，单位弧度（+0x48 / +0x44）。
 * 相对调整的 1/6/8 号消息游戏的相机不处理，都改成读当前值再发绝对值 */
#define DEG 0.017453292f
static float cam_f(void *cam, int off) { return *(float *)((uint8_t *)cam + off); }

static void set_zoom(void *cam, float v, int rel)
{
    if (rel) v += cam_f(cam, 0xa0);
    if (v < 0.5f) v = 0.5f;
    if (v > 300.0f) v = 300.0f;
    if (v > cam_f(cam, 0x10)) *(float *)((uint8_t *)cam + 0x10) = v;   /* 放宽最远距离 */
    p_cam_msg_f(cam, 2, v);
}

static void move_cam(void *scene, float x, float z)
{
    void *cam = p_get_cur_cam(scene);
    vec3 t;
    if (!cam) return;
    t.x = x;
    t.z = z;
    t.y = p_terrain_h(scene, x, 2000.0f, z);
    p_cam_msg_v(cam, 0, &t);   /* 0 = 设注视点，和 0x47a1d0 一样 */
}

static void cmd_loadmap(int argc, char **argv)
{
    const char *name = argc >= 2 ? argv[1] : "";
    float x = argc >= 4 ? (float)atof(argv[2]) : 128.0f;
    float z = argc >= 4 ? (float)atof(argv[3]) : 128.0f;
    void *cur = p_get_scene(), *scene;
    const char *c;
    char ok;
    DWORD t0;

    if (!name[0] || strlen(name) >= sizeof g_map) { reply("ERR 用法：loadmap <地图目录名> [x z]\n"); return; }
    for (c = name; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) {
            reply("ERR 地图名只能含小写字母、数字、下划线\n");
            return;
        }
    if (!map_sig_ok()) return;
    if (cur && cur != g_map_scene) {
        reply("ERR 当前是游戏自己的场景（录像或游戏中），换图要从登录界面开始（不带 -film 启动）\n");
        return;
    }
    unload_map();

    t0 = GetTickCount();
    log_line("GetOrCreate %s", name);
    scene = ((fn_scn_get)(uintptr_t)0x0041C6E0u)((void *)(uintptr_t)SCN_MGR, name);
    if (!scene) { reply("ERR 建场景失败\n"); return; }
    snprintf(g_map, sizeof g_map, "%s", name);
    g_map_scene = scene;
    log_line("Load %s %.1f %.1f", name, x, z);
    g_load_pct = -1;
    ok = ((fn_scn_load)(uintptr_t)0x0041B230u)((void *)(uintptr_t)SCN_MGR, name, x, z, load_progress, 0, NULL);
    if (!ok) {
        log_line("Load 失败，释放");
        ((fn_scn_release)(uintptr_t)0x0041BE30u)((void *)(uintptr_t)SCN_MGR, name);
        g_map[0] = 0;
        g_map_scene = NULL;
        reply("ERR 载入地图 %s 失败（没有这个目录？）\n", name);
        return;
    }
    log_line("SetScene / CreateCamera");
    ((fn_rnd_scene)(uintptr_t)0x0047A1A0u)((void *)(uintptr_t)RENDERER, scene);
    ((fn_rnd_cam)(uintptr_t)0x0047A1D0u)((void *)(uintptr_t)RENDERER, x, 0.0f, z);
    move_cam(scene, x, z);
    p_set_astro(scene, 12, 0);    /* 场景时间从 0:00 开始，改成中午；游戏里由服务器时间决定 */
    if (p_get_cur_cam(scene)) {   /* 游戏默认贴着注视点，拉远一点、稍微俯视 */
        set_zoom(p_get_cur_cam(scene), 10.0f, 0);
        p_cam_msg_f(p_get_cur_cam(scene), 5, 20.0f * DEG);
    }
    if (g_xui == 1) {   /* 有游戏内面板：界面保持显示（登录界面已被面板藏起来），告诉面板当前地图 */
        *(volatile int32_t *)(uintptr_t)UI_FLAG = 1;
        xui_call_int("void XXV_SetMap( int )", map_index(name));
    }
    reply("OK %s 已载入（%.1f 秒）scene=%p cam=%p%s\n", name, (GetTickCount() - t0) / 1000.0,
          scene, p_get_cur_cam(scene), g_xui == 1 ? " 游戏内面板" : "");
}

static void run_command(char *line)
{
    char *argv[8];
    int argc = 0;
    char *p = line, *save = NULL;
    void *scene = p_get_scene();

    for (p = strtok_r(line, " \t\r\n", &save); p && argc < 8; p = strtok_r(NULL, " \t\r\n", &save))
        argv[argc++] = p;
    if (argc == 0) { reply("OK\n"); return; }
    log_line("命令：%s（参数 %d 个）", argv[0], argc);

    if (!strcmp(argv[0], "help")) {
        reply("OK 命令：\n"
              "  info                         场景、相机位置\n"
              "  spawn <路径> [缩放] [类型] [装备串]  在相机目标处建模型；路径、类型同 cha_pic 第 2、11 列\n"
              "  list / sel <名字>            列出 / 选中模型\n"
              "  anims                        列出当前模型的全部动作\n"
              "  anim <动作> [循环0/1] [速度]  播放动作\n"
              "  stop                         回到待机动作（站立 zl / 休闲 xx）\n"
              "  equip <a*b*c> / unequip      加装备 / 清装备\n"
              "  scale <倍数>  rot <角度>  pos <x> <y> <z>  here\n"
              "  del / clear                  删除当前 / 全部模型\n"
              "  loadmap <地图> [x z]         在登录界面载入地图当背景（地图 = scn 下的目录名，如 qy_zhongyuan）\n"
              "  unloadmap                    卸掉本插件载入的地图\n"
              "  cam <x> <z> / camd <dx> <dz> 把相机注视点移到 / 平移；walk <前进> <右移> 按视线方向移动\n"
              "  zoom <距离> / yaw <度> / pitch <度>  相机距离、水平角、俯仰；+/- 开头为相对调整\n"
              "  astro [时] [分]              查看 / 设置场景时间（影响天光）；logic 0/1 停 / 开时间流动\n"
              "  ui 0/1                       隐藏 / 显示游戏界面\n"
              "  pause / resume               暂停 / 继续录像（场景就绪后会自动暂停；录像播完客户端会退出）\n");
        return;
    }
    if (!strcmp(argv[0], "loadmap")) { cmd_loadmap(argc, argv); return; }
    if (!strcmp(argv[0], "xcall")) {   /* 调试：xcall int GetLunarDay() / xcall void XXV_Show( int ) 1 */
        char sig[200] = "";
        int args[4];
        int i, n = 0, ret = 0x7fffffff, ok;
        for (i = 1; i < argc; i++) {
            if (argv[i][0] >= '0' && argv[i][0] <= '9' && i > 1 && strchr(sig, ')')) {
                if (n < 4) args[n++] = atoi(argv[i]);
                continue;
            }
            if (sig[0]) strncat(sig, " ", sizeof sig - strlen(sig) - 1);
            strncat(sig, argv[i], sizeof sig - strlen(sig) - 1);
        }
        ok = script_call(sig, strncmp(sig, "void ", 5) ? &ret : NULL, n, args);
        reply("OK call=%d ret=%d (0x%x) xui=%d sig=[%s]\n", ok, ret, ret, g_xui, sig);
        return;
    }
    if (!strcmp(argv[0], "unloadmap")) {
        if (!g_map[0]) { reply("ERR 没有本插件载入的地图\n"); return; }
        unload_map();
        reply("OK\n");
        return;
    }
    if (!strcmp(argv[0], "ui")) {
        volatile int32_t *flag = (volatile int32_t *)(uintptr_t)UI_FLAG;
        if (argc >= 2) *flag = atoi(argv[1]) ? 1 : 0;
        reply("OK ui=%d\n", (int)*flag);
        return;
    }
    if (!scene) { reply("ERR 还没有场景：先 loadmap <地图>（或用 -film 进到游戏画面）\n"); return; }
    if (!strcmp(argv[0], "zoom") || !strcmp(argv[0], "yaw") || !strcmp(argv[0], "pitch")) {
        void *cam = p_get_cur_cam(scene);
        const char *v = argc >= 2 ? argv[1] : "";
        int rel = v[0] == '+' || v[0] == '-';
        if (!cam || !v[0]) { reply("ERR 用法：%s <值>，+/- 开头表示相对调整\n", argv[0]); return; }
        if (!strcmp(argv[0], "zoom")) set_zoom(cam, (float)atof(v), rel);
        else {   /* 相对调整的消息（6/8）这个相机不处理，自己算好再发绝对值 */
            int yaw = !strcmp(argv[0], "yaw");
            float r = (float)atof(v) * DEG;
            if (rel) r += cam_f(cam, yaw ? 0x44 : 0x48);
            p_cam_msg_f(cam, yaw ? 7 : 5, r);
        }
        reply("OK\n");
        return;
    }
    if (!strcmp(argv[0], "astro")) {   /* SceneQTreeManager::SetAstro(时, 分)：游戏一天 = 现实 3 小时 */
        if (argc < 2) {
            uint16_t a = 0, b = 0;
            p_get_astro(scene, &a, &b);
            reply("OK %u %u  logic=%d\n", a, b, g_logic);
            return;
        }
        p_set_astro(scene, (uint16_t)atoi(argv[1]), (uint16_t)(argc >= 3 ? atoi(argv[2]) : 0));
        reply("OK\n");
        return;
    }
    if (!strcmp(argv[0], "bright")) {   /* bright <值> [毫秒]：有毫秒就用 BeginBrightness 渐变 */
        if (argc < 2) { reply("OK e54=%.3f\n", *(float *)((uint8_t *)scene + 0xe54)); return; }
        if (argc >= 3) p_begin_bright(scene, (float)atof(argv[1]), atoi(argv[2]));
        else p_set_bright(scene, (float)atof(argv[1]));
        reply("OK e54=%.3f\n", *(float *)((uint8_t *)scene + 0xe54));
        return;
    }
    if (!strcmp(argv[0], "apause") || !strcmp(argv[0], "aresume")) {   /* 暂停 / 继续播放动画 */
        g_anim_paused = !strcmp(argv[0], "apause");
        reply("OK paused=%d\n", g_anim_paused);
        return;
    }
    if (!strcmp(argv[0], "logic")) {   /* 每帧替场景调 SceneQTreeManager::Logic（虚表 +0x14） */
        if (argc >= 2) g_logic = atoi(argv[1]);
        reply("OK logic=%d\n", g_logic);
        return;
    }
    if (!strcmp(argv[0], "dark")) {
        if (argc < 2) { reply("ERR 用法：dark <0/1> [a] [b]\n"); return; }
        p_set_dark(scene, atoi(argv[1]), argc >= 3 ? atoi(argv[2]) : 0, argc >= 4 ? atoi(argv[3]) : 0);
        reply("OK\n");
        return;
    }
    if (!strcmp(argv[0], "peek")) {   /* 调试：读场景偏移处的 float/int */
        int off = argc >= 2 ? (int)strtol(argv[1], NULL, 16) : 0, i;
        reply("OK\n");
        for (i = 0; i < 8; i++) {
            uint8_t *q = (uint8_t *)scene + off + i * 4;
            reply("  +%x  %08x  %.4f\n", off + i * 4, *(uint32_t *)q, *(float *)q);
        }
        return;
    }
    if (!strcmp(argv[0], "cammsg")) {   /* 调试：直接发相机消息 */
        void *cam = p_get_cur_cam(scene);
        if (argc < 3 || !cam) { reply("ERR 用法：cammsg <类型> <浮点数>\n"); return; }
        p_cam_msg_f(cam, atoi(argv[1]), (float)atof(argv[2]));
        reply("OK\n");
        return;
    }
    if (!strcmp(argv[0], "walk")) {   /* 沿视线方向前进 f、向右平移 r（水平面上） */
        void *cam = p_get_cur_cam(scene);
        vec3 t, e;
        float fx, fz, len, f, r;
        if (argc < 3 || !cam) { reply("ERR 用法：walk <前进> <右移>\n"); return; }
        t = *p_cam_target(cam);
        e = *p_cam_eye(cam);
        fx = t.x - e.x; fz = t.z - e.z;
        len = sqrtf(fx * fx + fz * fz);
        if (len < 1e-4f) { fx = 0; fz = 1; } else { fx /= len; fz /= len; }
        f = (float)atof(argv[1]); r = (float)atof(argv[2]);
        /* 右方向 = 前方向在水平面上顺时针转 90 度（从上往下看，x 向右、z 向前） */
        move_cam(scene, t.x + fx * f + fz * r, t.z + fz * f - fx * r);
        reply("OK\n");
        return;
    }
    if (!strcmp(argv[0], "cam") || !strcmp(argv[0], "camd")) {
        vec3 t;
        float x, z;
        if (argc < 3) { reply("ERR 用法：cam <x> <z> / camd <dx> <dz>\n"); return; }
        if (!cam_target(scene, &t)) { reply("ERR 没有当前相机\n"); return; }
        x = (float)atof(argv[1]);
        z = (float)atof(argv[2]);
        if (!strcmp(argv[0], "camd")) { x += t.x; z += t.z; }
        move_cam(scene, x, z);
        reply("OK %.2f %.2f\n", x, z);
        return;
    }

    if (!strcmp(argv[0], "pause") || !strcmp(argv[0], "resume")) {
        int play = !strcmp(argv[0], "resume");
        reply(film_switch(play) ? "OK\n" : "ERR\n");
        return;
    }
    if (!strcmp(argv[0], "info")) {
        void *cam = p_get_cur_cam(scene);
        reply("OK scene=%p cam=%p\n", scene, cam);
        reply("  地图 %s  界面 %d\n", g_map[0] ? g_map : (scene == g_map_scene ? "?" : "（游戏自己的）"),
              (int)*(volatile int32_t *)(uintptr_t)UI_FLAG);
        reply("  录像 player=%p 暂停=%d 自动暂停 done=%d\n",
              *(void **)(uintptr_t)FILM_PLAYER_PTR, g_film_paused, g_ap_done);
        if (cam) {
            const vec3 *t = p_cam_target(cam), *e = p_cam_eye(cam);
            reply("  target %.2f %.2f %.2f\n  eye    %.2f %.2f %.2f\n", t->x, t->y, t->z, e->x, e->y, e->z);
            reply("  距离 %.1f（最远 %.0f） 水平角 %.0f 俯仰 %.0f\n", cam_f(cam, 0xa0), cam_f(cam, 0x10),
                  cam_f(cam, 0x44) / DEG, cam_f(cam, 0x48) / DEG);
            reply("  地面高度 %.2f\n", p_terrain_h(scene, t->x, t->y + 50.0f, t->z));
        }
        {
            int i, n = 0;
            for (i = 0; i < MAX_MODELS; i++) n += g_models[i].used;
            reply("  模型 %d 个，当前 %s\n", n, g_cur >= 0 && g_models[g_cur].used ? g_models[g_cur].name : "无");
        }
        return;
    }
    if (!strcmp(argv[0], "spawn")) {
        int slot = find_free();
        vc_string name, path;
        void *ctrl;
        vec3 pos = {0, 0, 0};
        char ok;
        float scale = argc >= 3 ? (float)atof(argv[2]) : 1.0f;
        /* 类型存进 CharacterCtrl+0x4b0：主角模型是 3，动作分部件（_ca/_tk/_hd）；怪物等是 1 */
        int type = 1, equip_arg = 3;
        if (argc >= 4 && argv[3][0] >= '0' && argv[3][0] <= '9') { type = atoi(argv[3]); equip_arg = 4; }
        if (argc < 2) { reply("ERR 用法：spawn <路径> [缩放] [类型] [装备串]\n"); return; }
        if (slot < 0) { reply("ERR 模型数量到上限 %d\n", MAX_MODELS); return; }
        if (!cam_target(scene, &pos)) { reply("ERR 没有当前相机\n"); return; }

        snprintf(g_models[slot].name, sizeof g_models[slot].name, "xxv_%d", g_next_id++);
        snprintf(g_models[slot].path, sizeof g_models[slot].path, "%s", argv[1]);
        p_str_ctor(&name, g_models[slot].name);
        log_line("CreateCharacter %s", g_models[slot].name);
        ctrl = p_create_cha(scene, &name, 0, type);
        p_str_dtor(&name);
        if (!ctrl) { reply("ERR CreateCharacter 返回空（名字重复？）\n"); return; }

        p_str_ctor(&path, argv[1]);
        log_line("CreateModel %s", argv[1]);
        ok = ((fn_create_model)(*(void ***)ctrl)[0x20 / 4])(ctrl, &path, 1, 0, 0, 0);
        p_str_dtor(&path);
        if (!ok) {
            vc_string n2;
            p_str_ctor(&n2, g_models[slot].name);
            p_destroy_cha(scene, &n2);
            p_str_dtor(&n2);
            reply("ERR CreateModel 失败：%s\n", argv[1]);
            return;
        }
        free_spot(scene, &pos, scale, slot);
        log_line("InitPos %.2f %.2f %.2f", pos.x, pos.y, pos.z);
        p_init_pos(ctrl, &pos);
        p_set_angle(ctrl, 0, 30);
        p_set_scaling(obj_of(ctrl), scale, 0);
        g_models[slot].used = 1;
        g_models[slot].ap_name[0] = 0;
        g_models[slot].ctrl = ctrl;
        g_models[slot].cha = -1;
        g_models[slot].walking = 0;
        {   /* 网页或命令行加的模型：按路径在角色表里找中文名，菜单标题用 */
            int k;
            if (!g_chars) load_char_table();
            for (k = 0; k < g_nchars; k++)
                if (!_stricmp(g_chars[k].path, argv[1])) { g_models[slot].cha = k; break; }
        }
        g_models[slot].angle = 0;
        g_models[slot].scale = scale;
        g_cur = slot;
        reply("OK %s ctrl=%p pos %.2f %.2f %.2f\n", g_models[slot].name, ctrl, pos.x, pos.y, pos.z);
        g_models[slot].type = type;
        g_models[slot].equips = argc > equip_arg ? apply_equips(ctrl, argv[equip_arg]) : 0;
        return;
    }
    if (!strcmp(argv[0], "list")) {
        int i, n = 0;
        reply("OK\n");
        for (i = 0; i < MAX_MODELS; i++) if (g_models[i].used) {
            const vec3 *pp = p_get_pos(g_models[i].ctrl);
            reply("%s %s  %s  (%.1f %.1f %.1f)  高 %.2f（引擎 %.2f × 缩放 %.2f）\n", i == g_cur ? "*" : " ", g_models[i].name,
                  g_models[i].path, pp->x, pp->y, pp->z, model_height(&g_models[i]),
                  p_get_height ? p_get_height(obj_of(g_models[i].ctrl)) : 0.0f, g_models[i].scale);
            n++;
        }
        if (!n) reply("  （没有模型）\n");
        return;
    }
    if (!strcmp(argv[0], "sel")) {
        int i;
        if (argc < 2) { reply("ERR 用法：sel <名字>\n"); return; }
        for (i = 0; i < MAX_MODELS; i++)
            if (g_models[i].used && !strcmp(g_models[i].name, argv[1])) { g_cur = i; reply("OK\n"); return; }
        reply("ERR 没有 %s\n", argv[1]);
        return;
    }
    if (!strcmp(argv[0], "clear")) {
        forget_models(scene);
        reply("OK\n");
        return;
    }

    {
        model_t *m = current();
        if (!m) return;
        if (!strcmp(argv[0], "anims")) { cmd_anims(m); return; }
        if (!strcmp(argv[0], "anim")) {
            vc_string a;
            char ok;
            int loop = argc >= 3 ? atoi(argv[2]) : 1;
            float speed = argc >= 4 ? (float)atof(argv[3]) : 1.0f;
            if (argc < 2) { reply("ERR 用法：anim <动作> [循环0/1] [速度]\n"); return; }
            p_str_ctor(&a, argv[1]);
            ok = p_add_anim(m->ctrl, &a, speed, loop, 0.0f, 0.0f, 1.0f, 1.0f, 0, 7);
            p_str_dtor(&a);
            if (ok) {   /* 重新计时 */
                snprintf(m->ap_name, sizeof m->ap_name, "%s", argv[1]);
                m->ap_speed = speed; m->ap_loop = loop; m->ap_off = 0; m->ap_base = g_logic_calls;
            }
            reply(ok ? "OK\n" : "ERR AddAnimation 失败（动作名不对？用 anims 查）\n");
            return;
        }
        if (!strcmp(argv[0], "stop")) { cmd_stop(m); return; }
        if (!strcmp(argv[0], "raychk")) {   /* 调试：头顶投影到窗口，再用 GetRay 打回去，看射线偏多少 */
            void *cam = p_get_camera(scene);
            const float *M = cam && p_cam_final ? p_cam_final(cam) : NULL;
            const vec3 *p = p_get_pos(m->ctrl);
            RECT rc;
            float x = p->x, y = p->y + model_height(m), z = p->z, sx, sy;
            float kx[3] = {1, 0, 0}, ky[3] = {1, 0, 0};
            int k;
            if (!M || !GetClientRect(g_hwnd, &rc)) { reply("ERR 没有相机矩阵\n"); return; }
            {
                float cx = x * M[0] + y * M[4] + z * M[8] + M[12];
                float cy = x * M[1] + y * M[5] + z * M[9] + M[13];
                float cw = x * M[3] + y * M[7] + z * M[11] + M[15];
                sx = (cx / cw + 1) * 0.5f * rc.right;
                sy = (1 - cy / cw) * 0.5f * rc.bottom;
            }
            kx[1] = 1024.0f / rc.right; ky[1] = 768.0f / rc.bottom;
            kx[2] = argc >= 3 ? (float)atof(argv[1]) : 1; ky[2] = argc >= 3 ? (float)atof(argv[2]) : 1;
            reply("OK 头顶 → 窗口 %.1f,%.1f（客户区 %ldx%ld）\n", sx, sy, rc.right, rc.bottom);
            for (k = 0; k < 3; k++) {
                vec3 o, d;
                float len, vx, vy, vz, vl, dot;
                if (!p_get_ray(scene, (int)(sx * kx[k]), (int)(sy * ky[k]), &o, &d)) continue;
                d.x -= o.x; d.y -= o.y; d.z -= o.z;
                len = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
                vx = x - o.x; vy = y - o.y; vz = z - o.z; vl = sqrtf(vx * vx + vy * vy + vz * vz);
                dot = (d.x * vx + d.y * vy + d.z * vz) / len / vl;
                reply("  缩放 %.3f,%.3f：偏 %.2f 度\n", kx[k], ky[k], acosf(dot > 1 ? 1 : dot) * 57.2958f);
            }
            return;
        }
        if (!strcmp(argv[0], "apos") || !strcmp(argv[0], "aseek")) {
            /* apos [动作]：这个模型当前在播的动画、速度、循环，以及当前帧 / 总帧数 / 时长 / 是否暂停。
             * 不带动作名就查这个模型自己记的（网页切回模型时用），没选过动画 name 为空。
             * aseek <动作> <帧> [标志]：跳到某一帧（SeekAnimationFrame 最后一个 bool 的含义没查清，默认 0） */
            HMODULE core = GetModuleHandleA("pge_core.dll");
            typedef float (__thiscall *fn_dur)(void *ctrl, vc_string *n, int lock);
            typedef int (__thiscall *fn_num)(void *ctrl, vc_string *n, int lock);
            typedef char (__thiscall *fn_seek)(void *ctrl, vc_string *n, int frame, char flag);
            fn_dur dur = (fn_dur)GetProcAddress(core, "?GetAnimationDuration@CharacterCtrl@pge@@UAEMABV" STR_T "W4eANIMATION_LOCK@12@@Z");
            fn_num num = (fn_num)GetProcAddress(core, "?GetAnimationFrameNum@CharacterCtrl@pge@@UAEHABV" STR_T "W4eANIMATION_LOCK@12@@Z");
            fn_seek seek = (fn_seek)GetProcAddress(core, "?SeekAnimationFrame@CharacterCtrl@pge@@UAE_NABV" STR_T "H_N@Z");
            int is_seek = !strcmp(argv[0], "aseek");
            vc_string a;
            const char *an = argc >= 2 ? argv[1] : m->ap_name;
            if ((is_seek && argc < 3) || !dur || !num || (is_seek && !seek)) {
                reply("ERR 用法：apos [动作] / aseek <动作> <帧> [标志]（或找不到导出）\n");
                return;
            }
            if (!an[0]) {
                reply("OK name= speed=1 loop=1 cur=0 frames=0 dur=0.000 paused=%d\n", g_anim_paused);
                return;
            }
            p_str_ctor(&a, an);
            {
                int frames = num(m->ctrl, &a, 7);
                float d = dur(m->ctrl, &a, 7), t = 0;
                if (is_seek) {
                    int f = atoi(argv[2]);
                    char ok = seek(m->ctrl, &a, f, argc >= 4 ? (char)atoi(argv[3]) : 0);
                    if (g_anim_paused) g_step_once = 1;   /* 暂停时补调一次 Logic，画面才会更新 */
                    if (!ok) { p_str_dtor(&a); reply("ERR SeekAnimationFrame 失败\n"); return; }
                    if (strcmp(m->ap_name, an)) { snprintf(m->ap_name, sizeof m->ap_name, "%s", an); m->ap_speed = 1.0f; m->ap_loop = 1; }
                    m->ap_off = frames > 0 ? d * f / frames : 0; m->ap_base = g_logic_calls;
                }
                if (!strcmp(m->ap_name, an) && d > 0) {
                    t = m->ap_off + (g_logic_calls - m->ap_base) * m->ap_speed / 30.0f;
                    if (m->ap_loop) t = fmodf(t, d); else if (t > d) t = d;
                }
                reply("OK name=%s speed=%g loop=%d cur=%d frames=%d dur=%.3f paused=%d\n",
                      an, m->ap_speed, m->ap_loop, d > 0 ? (int)(t / d * frames) : 0, frames, d, g_anim_paused);
            }
            p_str_dtor(&a);
            return;
        }
        if (!strcmp(argv[0], "alpha")) {   /* 调试：alpha → 当前 / 目标透明度、是否在渐变；alpha <值> [毫秒] → 设透明度 */
            HMODULE core = GetModuleHandleA("pge_core.dll");
            typedef float (__thiscall *fn_getf)(void *obj);
            typedef char (__thiscall *fn_getb)(void *obj);
            typedef void (__thiscall *fn_seta)(void *obj, float a, int ms);
            fn_getf ga = (fn_getf)GetProcAddress(core, "?GetAlpha@StaticObjCtrl@pge@@QAEMXZ");
            fn_getf gt = (fn_getf)GetProcAddress(core, "?GetTargetAlpha@StaticObjCtrl@pge@@QAEMXZ");
            fn_getb gl = (fn_getb)GetProcAddress(core, "?IsAlphaLerp@StaticObjCtrl@pge@@QAE_NXZ");
            fn_seta sa = (fn_seta)GetProcAddress(core, "?SetAlpha@StaticObjCtrl@pge@@QAEXMH@Z");
            if (!ga || !gt || !gl || !sa) { reply("ERR 找不到透明度导出\n"); return; }
            if (argc >= 2) sa(obj_of(m->ctrl), (float)atof(argv[1]), argc >= 3 ? atoi(argv[2]) : 0);
            reply("OK alpha=%.3f target=%.3f lerp=%d\n", ga(obj_of(m->ctrl)), gt(obj_of(m->ctrl)), gl(obj_of(m->ctrl)) ? 1 : 0);
            return;
        }
        if (!strcmp(argv[0], "malpha")) {   /* 调试：malpha <值> 调 SetModeAlpha；mlock <0|1> 调 LockModeAlpha */
            HMODULE core = GetModuleHandleA("pge_core.dll");
            typedef void (__thiscall *fn_setm)(void *obj, float a);
            typedef void (__thiscall *fn_lock)(void *obj, char b);
            fn_setm sm = (fn_setm)GetProcAddress(core, "?SetModeAlpha@StaticObjCtrl@pge@@QAEXM@Z");
            if (!sm || argc < 2) { reply("ERR 用法：malpha <值>\n"); return; }
            sm(obj_of(m->ctrl), (float)atof(argv[1]));
            reply("OK\n");
            return;
        }
        if (!strcmp(argv[0], "mlock")) {
            HMODULE core = GetModuleHandleA("pge_core.dll");
            typedef void (__thiscall *fn_lock)(void *obj, char b);
            fn_lock lk = (fn_lock)GetProcAddress(core, "?LockModeAlpha@StaticObjCtrl@pge@@QAEX_N@Z");
            if (!lk || argc < 2) { reply("ERR 用法：mlock <0|1>\n"); return; }
            lk(obj_of(m->ctrl), (char)atoi(argv[1]));
            reply("OK\n");
            return;
        }
        if (!strcmp(argv[0], "aprobe")) {   /* 调试：动作时长、帧数、当前帧，用来量动作播放速度 */
            HMODULE core = GetModuleHandleA("pge_core.dll");
            typedef int (__thiscall *fn_cur)(void *obj, vc_string *n);
            typedef float (__thiscall *fn_dur)(void *ctrl, vc_string *n, int lock);
            typedef int (__thiscall *fn_num)(void *ctrl, vc_string *n, int lock);
            fn_cur cur = (fn_cur)GetProcAddress(core, "?GetAnimationCurFrame@StaticObjCtrl@pge@@QAEHABV" STR_T "@Z");
            fn_dur dur = (fn_dur)GetProcAddress(core, "?GetAnimationDuration@CharacterCtrl@pge@@UAEMABV" STR_T "W4eANIMATION_LOCK@12@@Z");
            fn_num num = (fn_num)GetProcAddress(core, "?GetAnimationFrameNum@CharacterCtrl@pge@@UAEHABV" STR_T "W4eANIMATION_LOCK@12@@Z");
            vc_string a;
            if (argc < 2 || !cur || !dur || !num) { reply("ERR 用法：aprobe <动作>（或找不到导出）\n"); return; }
            p_str_ctor(&a, argv[1]);
            reply("OK dur=%.3f frames=%d cur=%d tick=%lu frames_ticked=%ld\n",
                  dur(m->ctrl, &a, 7), num(m->ctrl, &a, 7), cur(obj_of(m->ctrl), &a), GetTickCount(), g_tick_count);
            p_str_dtor(&a);
            return;
        }
        if (!strcmp(argv[0], "equip")) {
            if (argc < 2) { reply("ERR 用法：equip <a*b*c>\n"); return; }
            reply("OK\n");
            m->equips += apply_equips(m->ctrl, argv[1]);
            return;
        }
        if (!strcmp(argv[0], "unequip")) { p_cls_equip(obj_of(m->ctrl)); m->equips = 0; reply("OK\n"); return; }
        if (!strcmp(argv[0], "scale")) {
            if (argc < 2) { reply("ERR 用法：scale <倍数>\n"); return; }
            m->scale = (float)atof(argv[1]);
            p_set_scaling(obj_of(m->ctrl), m->scale, 0);
            reply("OK\n");
            return;
        }
        if (!strcmp(argv[0], "rot")) {
            if (argc < 2) { reply("ERR 用法：rot <角度>\n"); return; }
            m->angle = ((atoi(argv[1]) % 360) + 360) % 360;
            p_set_angle(m->ctrl, m->angle, 30);
            /* SetTargetAngle 只写目标方向（MovableObject+0x64），转身要靠移动逻辑每帧把当前方向（+0x3c）转过去；
               这里的模型没有区域节点，那一步不跑，所以直接把目标方向抄成当前方向 */
            memcpy((uint8_t *)m->ctrl + 0x3c, (uint8_t *)m->ctrl + 0x64, sizeof(vec3));
            reply("OK\n");
            return;
        }
        if (!strcmp(argv[0], "pos") || !strcmp(argv[0], "here")) {
            vec3 v;
            if (!strcmp(argv[0], "here")) {
                if (!cam_target(scene, &v)) { reply("ERR 没有当前相机\n"); return; }
            } else {
                if (argc < 4) { reply("ERR 用法：pos <x> <y> <z>\n"); return; }
                v.x = (float)atof(argv[1]); v.y = (float)atof(argv[2]); v.z = (float)atof(argv[3]);
            }
            p_init_pos(m->ctrl, &v);
            reply("OK %.2f %.2f %.2f\n", v.x, v.y, v.z);
            return;
        }
        if (!strcmp(argv[0], "del")) {
            vc_string n;
            p_str_ctor(&n, m->name);
            p_destroy_cha(scene, &n);
            p_str_dtor(&n);
            m->used = 0;
            g_cur = -1;
            reply("OK\n");
            return;
        }
    }
    reply("ERR 未知命令 %s，输入 help 查看\n", argv[0]);
}

/* ---------- 主线程钩子 ---------- */

/* 录像只有几十秒，播完客户端就会退出。场景和相机就绪 1.5 秒后（等录像把相机摆好）自动暂停一次。 */
static void auto_pause(void)
{
#define done g_ap_done
#define ready_ticks g_ap_ready
    void *scene;
    if (done || g_film_paused) { done = 1; return; }
    if (!strstr(GetCommandLineA(), "-film")) { done = 1; return; }   /* 只在录像模式下自动暂停 */
    scene = p_get_scene();

    if (!scene || !p_get_cur_cam(scene) || !*(void **)(uintptr_t)FILM_PLAYER_PTR) { ready_ticks = 0; return; }
    /* 窗口在后台时游戏每秒只跑几帧，所以按时间算，不按帧数 */
    if (!ready_ticks) { ready_ticks = (int)GetTickCount() | 1; return; }
    if ((int)GetTickCount() - ready_ticks < 1500) return;
    done = 1;
    g_reply_len = 0;
    if (film_switch(0)) log_line("场景就绪，录像已自动暂停");
    else log_line("自动暂停失败：%.200s", g_reply);
#undef done
#undef ready_ticks
}

/* ---------- 鼠标键盘控制相机（只在插件载入的地图上） ----------
 * 登录界面不处理游戏里的相机操作，这里把游戏窗口子类化：右键拖动转视角、滚轮拉近拉远，
 * 界面隐藏时 WASD 平移（按住 Shift 加速）、F 对准当前模型。窗口过程只累计增量，到 Tick 里再调引擎。 */
static WNDPROC g_old_proc;
static volatile LONG g_mdx, g_mdy, g_wheel;
static int g_rdrag;
static POINT g_rlast;
static DWORD g_last_tick;

static int input_active(void)
{
    /* 界面隐藏时，或者显示的只是我们的地图面板（登录界面已藏起来）时 */
    return g_map_scene && p_get_scene() == g_map_scene &&
           (*(volatile int32_t *)(uintptr_t)UI_FLAG == 0 || g_xui == 1);
}

static LRESULT CALLBACK view_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (g_xui == 1 && msg == WM_KEYDOWN && wp == VK_TAB) {   /* Tab 切换到下一个模型（地图列表靠右上角「切换地图」按钮开） */
        if (!(lp & (1 << 30))) InterlockedExchange(&g_tab_next, 1);   /* 按住不放不连续切 */
        return 0;
    }
    if (input_active()) {
        switch (msg) {
        case WM_LBUTTONDOWN:                           /* 只记位置，照常交给游戏界面 */
            InterlockedExchange(&g_lclick_x, (short)LOWORD(lp));
            InterlockedExchange(&g_lclick_y, (short)HIWORD(lp));
            break;
        case WM_RBUTTONDOWN:
            g_rdrag = 1;
            g_rlast.x = (short)LOWORD(lp);
            g_rlast.y = (short)HIWORD(lp);
            SetCapture(h);
            return 0;
        case WM_RBUTTONUP:
            if (g_rdrag) { g_rdrag = 0; ReleaseCapture(); }
            return 0;
        case WM_MOUSEMOVE:
            if (g_rdrag && (wp & MK_RBUTTON)) {
                int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
                InterlockedExchangeAdd(&g_mdx, x - g_rlast.x);
                InterlockedExchangeAdd(&g_mdy, y - g_rlast.y);
                g_rlast.x = x;
                g_rlast.y = y;
                return 0;
            }
            if (g_rdrag) { g_rdrag = 0; ReleaseCapture(); }
            break;
        case WM_MOUSEWHEEL:
            InterlockedExchangeAdd(&g_wheel, (short)HIWORD(wp));
            return 0;
        case WM_RBUTTONDBLCLK:
            return 0;
        }
    } else if (g_rdrag) {
        g_rdrag = 0;
        ReleaseCapture();
    }
    return CallWindowProcA(g_old_proc, h, msg, wp, lp);
}

static BOOL CALLBACK pick_window(HWND h, LPARAM lp)
{
    RECT r;
    HWND *best = (HWND *)lp;
    if (!IsWindowVisible(h) || !GetClientRect(h, &r) || r.right < 320 || r.bottom < 240) return TRUE;
    if (!*best) *best = h;
    else {
        RECT rb;
        GetClientRect(*best, &rb);
        if ((long)r.right * r.bottom > (long)rb.right * rb.bottom) *best = h;
    }
    return TRUE;
}

static void hook_window(void)
{
    static DWORD next_try;
    HWND h = NULL;
    if (g_hwnd || GetTickCount() < next_try) return;
    next_try = GetTickCount() + 1000;
    EnumThreadWindows(GetCurrentThreadId(), pick_window, (LPARAM)&h);   /* 主循环线程就是窗口线程 */
    if (!h) return;
    g_old_proc = (WNDPROC)SetWindowLongPtrA(h, GWLP_WNDPROC, (LONG_PTR)view_proc);
    if (!g_old_proc) { log_line("子类化游戏窗口失败：%lu", GetLastError()); return; }
    g_hwnd = h;
    log_line("已接管游戏窗口 %p 的鼠标", (void *)h);
}

/* 窗口标题：游戏用 GBK 写的“寻仙”，这个 Wine 环境不是中文代码页，标题成了乱码。
   直接用 DefWindowProcW 设 Unicode 标题（窗口是 ANSI 子类化的，SetWindowTextW 会再按代码页转一次），
   每 2 秒查一次，游戏改回去就再设 */
static void fix_title(void)
{
    static const wchar_t title[] = L"寻仙";
    static DWORD next;
    wchar_t cur[64];
    if (!g_hwnd || GetTickCount() < next) return;
    next = GetTickCount() + 2000;
    cur[0] = 0;
    InternalGetWindowText(g_hwnd, cur, 64);
    if (wcscmp(cur, title)) DefWindowProcW(g_hwnd, WM_SETTEXT, 0, (LPARAM)title);
}

/* WASD 让选中的模型走（相对镜头方向，Shift 跑），镜头跟着走；松手回待机。没选中模型时 WASD 还是平移镜头 */
static int g_kw_slot = -1, g_kw_run;

static void key_walk_stop(void)
{
    if (g_kw_slot < 0) return;
    if (g_models[g_kw_slot].used) { g_reply_len = 0; cmd_stop(&g_models[g_kw_slot]); }
    g_kw_slot = -1;
}

static void key_walk_move(model_t *m, float dx, float dz, float dt, int run)
{
    static const char *const walk[] = {"zl01", "zl", "pb01", "pb"};
    static const char *const jog[] = {"pb01", "pb", "zl01", "zl"};
    int slot = (int)(m - g_models);
    float len = sqrtf(dx * dx + dz * dz), step;
    const vec3 *p;
    vec3 np;
    if (len < 1e-4f) return;
    dx /= len; dz /= len;
    if (g_kw_slot != slot || g_kw_run != run) {   /* 刚开始走，或者换了模型 / 走跑切换 */
        if (g_kw_slot >= 0 && g_kw_slot != slot) key_walk_stop();
        m->walking = 0;          /* 点地走路被打断 */
        m->ap_name[0] = 0;       /* 动画换了，网页的“当前动画”清掉 */
        play_first(m, run ? jog : walk, 4, 1);
        g_kw_slot = slot; g_kw_run = run;
    }
    face_dir(m, dx, dz);
    step = (run ? 5.0f : 2.5f) * dt;   /* 每秒 2.5 个单位和 zl01 的步子差不多 */
    p = p_get_pos(m->ctrl);
    np.x = p->x + dx * step;
    np.z = p->z + dz * step;
    np.y = p_terrain_h(g_map_scene, np.x, p->y + 3.0f, np.z);
    p_init_pos(m->ctrl, &np);
    move_cam(g_map_scene, np.x, np.z);
}

static void apply_input(void)
{
    DWORD now = GetTickCount();
    float dt = g_last_tick ? (now - g_last_tick) / 1000.0f : 0.0f;
    LONG dx = InterlockedExchange(&g_mdx, 0), dy = InterlockedExchange(&g_mdy, 0);
    LONG wheel = InterlockedExchange(&g_wheel, 0);
    void *cam;
    g_last_tick = now;
    if (dt > 0.2f) dt = 0.2f;
    if (!input_active() || !(cam = p_get_cur_cam(g_map_scene))) { key_walk_stop(); return; }
    if (dx || dy) {
        float pitch = cam_f(cam, 0x48) + dy * 0.006f;
        if (pitch > 85.0f * DEG) pitch = 85.0f * DEG;
        if (pitch < -30.0f * DEG) pitch = -30.0f * DEG;
        if (dx) p_cam_msg_f(cam, 7, cam_f(cam, 0x44) + dx * 0.008f);
        if (dy) p_cam_msg_f(cam, 5, pitch);
    }
    if (wheel) {   /* 每格 120：向前滚拉近 */
        float d = cam_f(cam, 0xa0);
        int notches = wheel / 120 ? wheel / 120 : (wheel > 0 ? 1 : -1);
        while (notches > 0) { d *= 0.88f; notches--; }
        while (notches < 0) { d /= 0.88f; notches++; }
        set_zoom(cam, d, 0);
    }
    if (g_xui_list) { key_walk_stop(); return; }   /* 地图列表开着时可能在搜索框里打字，不响应 WASD/F */
    if (GetForegroundWindow() == g_hwnd) {   /* F：相机对准当前模型 */
        static int f_down;
        int down = (GetAsyncKeyState('F') & 0x8000) != 0;
        if (down && !f_down && g_cur >= 0 && g_models[g_cur].used) {
            const vec3 *mp = p_get_pos(g_models[g_cur].ctrl);
            move_cam(g_map_scene, mp->x, mp->z);
        }
        f_down = down;
    }
    if (dt > 0 && GetForegroundWindow() == g_hwnd) {
        float f = 0, r = 0, speed;
        if (GetAsyncKeyState('W') & 0x8000) f += 1;
        if (GetAsyncKeyState('S') & 0x8000) f -= 1;
        if (GetAsyncKeyState('D') & 0x8000) r += 1;
        if (GetAsyncKeyState('A') & 0x8000) r -= 1;
        if (f || r) {
            vec3 t = *p_cam_target(cam), e = *p_cam_eye(cam);
            float fx = t.x - e.x, fz = t.z - e.z, len = sqrtf(fx * fx + fz * fz);
            int shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            if (len < 1e-4f) { fx = 0; fz = 1; } else { fx /= len; fz /= len; }
            if (g_cur >= 0 && g_models[g_cur].used) {
                key_walk_move(&g_models[g_cur], fx * f + fz * r, fz * f - fx * r, dt, shift);
            } else {
                speed = (shift ? 40.0f : 12.0f) * dt;
                move_cam(g_map_scene, t.x + (fx * f + fz * r) * speed, t.z + (fz * f - fx * r) * speed);
            }
        } else key_walk_stop();
    } else key_walk_stop();
}

/* Tab：选中下一个模型（按摆放顺序，到头回第一个），头顶的“当前选中”跟着走 */
static void tab_tick(void)
{
    int i, n;
    if (!InterlockedExchange(&g_tab_next, 0)) return;
    for (n = 1; n <= MAX_MODELS; n++) {
        i = ((g_cur < 0 ? -1 : g_cur) + n) % MAX_MODELS;
        if (g_models[i].used) { g_cur = i; log_line("Tab 选中 %s", g_models[i].name); return; }
    }
}

/* 引擎会按镜头位置给角色做“模式透明度”淡出，转开视角再回来有时淡出后不恢复，整个模型半透明。
   查看器里的模型一律不要淡出：每隔一阵把模式透明度复位成 1、解除锁定 */
static void keep_opaque(void)
{
    static void (__thiscall *set_mode)(void *, float);
    static void (__thiscall *lock_mode)(void *, char);
    static int inited;
    int i;
    if (g_tick_count % 10) return;
    if (!inited) {
        HMODULE core = GetModuleHandleA("pge_core.dll");
        inited = 1;
        if (core) {
            set_mode = (void (__thiscall *)(void *, float))GetProcAddress(core, "?SetModeAlpha@StaticObjCtrl@pge@@QAEXM@Z");
            lock_mode = (void (__thiscall *)(void *, char))GetProcAddress(core, "?LockModeAlpha@StaticObjCtrl@pge@@QAEX_N@Z");
        }
    }
    if (!set_mode || !lock_mode) return;
    for (i = 0; i < MAX_MODELS; i++) {
        if (!g_models[i].used || !g_models[i].ctrl) continue;
        lock_mode(obj_of(g_models[i].ctrl), 0);
        set_mode(obj_of(g_models[i].ctrl), 1.0f);
    }
}

static void __thiscall hook_tick(void *engine)
{
    g_tick_count++;
    auto_pause();
    hook_window();
    xui_tick();
    tab_tick();
    keep_opaque();
    xui_pending_tick();
    xui_char_tick();
    xui_menu_tick();
    xui_head_tick();
    fix_title();
    apply_input();
    /* SceneQTreeManager::Logic 每调一次动作就前进固定的一帧（1/30 秒；游戏固定 30 帧/秒调它），
       不能每帧都调：窗口在前台时有 100 多帧/秒，动作会快好几倍。按真实时间每 1/30 秒调一次，
       落后太多时最多补 3 次。时间用 1/3 毫秒计，免得 33.3 毫秒取整累积误差 */
    if (g_logic && g_map_scene && p_get_scene() == g_map_scene && (!g_anim_paused || g_step_once)) {
        static unsigned long long last;
        unsigned long long now = (unsigned long long)GetTickCount() * 3;
        int n = 0;
        if (g_step_once) { g_step_once = 0; last = now - 100; }   /* 只补一次 */
        if (!last || now - last > 3000) last = now - 100;
        while (now - last >= 100 && n < 3) {
            walk_step(g_map_scene);
            ((void (__thiscall *)(void *))(*(void ***)g_map_scene)[5])(g_map_scene);
            g_logic_calls++;
            last += 100;
            n++;
        }
        if (now - last >= 100) last = now;
    }
    if (g_has_cmd == 1 && xui_defer_command(g_cmd)) {
        /* 等载入画面画出来 */
    } else if (InterlockedCompareExchange(&g_has_cmd, 2, 1) == 1) {   /* 1 排队中 → 2 执行中 */
        g_reply_len = 0;
        g_reply[0] = 0;
        run_command(g_cmd);
        log_line("完成：%.200s", g_reply);
        if (g_xui == 1 && !strcmp(g_cmd, "loadmap") && strncmp(g_reply, "OK", 2))
            xui_call_int("void XXV_SetMap( int )", -1);   /* 失败时收起载入画面 */
        InterlockedExchange(&g_has_cmd, 0);
        SetEvent(g_done);
    }
    p_orig_tick(engine);
}

/* ---------- 网络线程 ---------- */

static int send_all(SOCKET s, const char *d, int n)
{
    while (n > 0) {
        int k = send(s, d, n, 0);
        if (k <= 0) return 0;
        d += k;
        n -= k;
    }
    return 1;
}

static void serve_client(SOCKET c)
{
    char buf[1024];
    int len = 0;
    send_all(c, "READY xxviewer\n", 15);
    for (;;) {
        char *nl;
        int n = recv(c, buf + len, (int)sizeof buf - 1 - len, 0);
        if (n <= 0) return;
        len += n;
        buf[len] = 0;
        while ((nl = memchr(buf, '\n', (size_t)len)) != NULL) {
            int linelen = (int)(nl - buf);
            EnterCriticalSection(&g_lock);
            memcpy(g_cmd, buf, (size_t)linelen);
            g_cmd[linelen] = 0;
            ResetEvent(g_done);
            InterlockedExchange(&g_has_cmd, 1);
            if (WaitForSingleObject(g_done, 10000) == WAIT_OBJECT_0) {
                send_all(c, g_reply, g_reply_len);
            } else {
                /* 游戏主循环没在跑（例如还在加载）：撤回这条命令 */
                static const char timeout_msg[] = "ERR 主线程 10 秒内没执行命令\n";
                if (InterlockedCompareExchange(&g_has_cmd, 0, 1) == 1)
                    send_all(c, timeout_msg, (int)sizeof timeout_msg - 1);
                else if (WaitForSingleObject(g_done, 180000) == WAIT_OBJECT_0)   /* 已在执行（如载入地图） */
                    send_all(c, g_reply, g_reply_len);
            }
            send_all(c, ".\n", 2);
            LeaveCriticalSection(&g_lock);
            memmove(buf, nl + 1, (size_t)(len - linelen - 1));
            len -= linelen + 1;
        }
        if (len >= (int)sizeof buf - 1) len = 0;
    }
}

static DWORD WINAPI server_thread(LPVOID unused)
{
    WSADATA wsa;
    SOCKET ls;
    struct sockaddr_in addr;
    const char *port_env = getenv("XXVIEWER_PORT");
    int port = port_env ? atoi(port_env) : DEFAULT_PORT;
    BOOL yes = TRUE;
    (void)unused;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { log_line("WSAStartup 失败"); return 1; }
    ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(ls, 1) != 0) {
        log_line("监听 127.0.0.1:%d 失败：%d", port, WSAGetLastError());
        return 1;
    }
    log_line("命令端口 127.0.0.1:%d 已开", port);
    for (;;) {
        SOCKET c = accept(ls, NULL, NULL);
        if (c == INVALID_SOCKET) continue;
        log_line("客户端已连上");
        serve_client(c);
        closesocket(c);
        log_line("客户端断开");
    }
}

/* ---------- 安装 ---------- */

static void open_log(HMODULE self)
{
    char path[MAX_PATH];
    char *slash;
    GetModuleFileNameA(self, path, MAX_PATH);
    slash = strrchr(path, '\\');
    if (slash) strcpy(slash + 1, "xxviewer.log");
    else strcpy(path, "xxviewer.log");
    g_log = fopen(path, "a");
    snprintf(g_dir, sizeof g_dir, "%s", path);
    if ((slash = strrchr(g_dir, '\\'))) slash[1] = 0;
    else g_dir[0] = 0;
}

static int install_tick_hook(void)
{
    void **slot = (void **)(uintptr_t)IAT_TICK;
    FARPROC tick = GetProcAddress(GetModuleHandleA("pge_core.dll"), "?Tick@Engine@pge@@QAEXXZ");
    DWORD old;
    if (!tick || *slot != (void *)tick) {
        log_line("IAT 0x%08X 的值 %p 不是 Engine::Tick %p，客户端版本不对，不装钩子", IAT_TICK, *slot, tick);
        return 0;
    }
    p_orig_tick = (fn_tick)(void *)tick;
    if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old)) {
        log_line("VirtualProtect 失败：%lu", GetLastError());
        return 0;
    }
    *slot = (void *)hook_tick;
    VirtualProtect(slot, 4, old, &old);
    log_line("Engine::Tick 钩子已装在 IAT 0x%08X", IAT_TICK);
    return 1;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        open_log(inst);
        log_line("xxviewer 已加载");
        InitializeCriticalSection(&g_lock);
        g_done = CreateEventA(NULL, TRUE, FALSE, NULL);
        /* 游戏退出时会先卸载插件，而 IAT 里的 Tick 还指向本 DLL，下一帧就会崩溃。
         * 把自己钉住，进程结束前都不卸载。 */
        {
            HMODULE pinned;
            if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                    (LPCSTR)(void *)hook_tick, &pinned))
                log_line("钉住 DLL 失败：%lu", GetLastError());
        }
        if (resolve() && install_tick_hook()) {
            CloseHandle(CreateThread(NULL, 0, server_thread, NULL, 0, NULL));
        }
    }
    return TRUE;
}
