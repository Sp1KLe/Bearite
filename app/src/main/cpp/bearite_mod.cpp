/*
 * Встроенный мод Bearite (libbearite_mod.so). Собирается вместе с лаунчером и грузится в игру как обычный
 * нативный мод, подтверждать его не нужно.
 *
 * Делает движок карт: читает файлы <filesDir>/maps/<id>.map, которые правятся во вкладке «Карты» меню Bearite,
 * и строит по ним объекты в текущей сцене (примитивы Unity с цветом и коллайдером). Изменения файла
 * применяются на лету. Состояние движка пишется в maps/_state.txt (сцена, позиция камеры, ошибки),
 * его читает редактор.
 *
 * Карта может быть «отдельным миром» (world=1): тогда остальной мир скрывается (рендереры и коллайдеры
 * выключаются), игрок переносится на точку появления карты, небо заливается цветом карты. При выходе всё
 * возвращается. У объектов могут быть свои текстуры: сырые RGBA-файлы из maps/textures/<id>.tex.
 *
 * Все вызовы Unity должны идти из главного потока, поэтому движок «тикает» из хуков на Time.get_*,
 * которые игра вызывает каждый кадр. Camera.get_main не трогаем: его перехватывают другие моды (например зум),
 * а Dobby не умеет вешать два хука на одну функцию.
 */
#include <cmath>
#include <dlfcn.h>
#include <algorithm>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <vector>

#include "bearite_api.h"
#include "bearite_il2cpp.h"

namespace {

const BeariteApi* A = nullptr;
const char* ID = "bearite";

// ------------------------------------------------------------------ IL2CPP

// в Unity 6 GC-handle - 64-битное значение (указатель), uint32 его обрезает и ломает
uintptr_t (*gch_new)(void*, int);
void* (*gch_target)(uintptr_t);
void (*gch_free)(uintptr_t);
void* (*obj_unbox)(void*);
void* (*obj_class)(void*);
const char* (*class_name)(void*);
const uint16_t* (*str_chars)(void*);
int (*str_len)(void*);
void* (*class_type)(void*);
void* (*type_object)(void*);
void* (*class_methods)(void*, void**);
const char* (*method_name)(void*);
uint32_t (*method_pcount)(void*);
void* (*method_param)(void*, uint32_t);
void* (*class_from_type)(void*);
void* (*obj_new)(void*);
void* (*arr_new)(void*, uintptr_t);
void* (*get_corlib)();

template <typename T>
T sym(const char* n) { return reinterpret_cast<T>(A->il2cpp_symbol(n)); }

void logf_(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf_(const char* fmt, ...) {
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    A->log(ID, buf);
}

int g_exc_logged = 0;
bool g_in_sync = false;       // идёт построение объектов: каждый вызов пишем в _guard
// Il2CppArray: klass, monitor, bounds, max_length (по размеру указателя: 16 байт на arm32, 32 на arm64), дальше элементы
inline uintptr_t arr_len(void* a) { return *(const uintptr_t*)((const uint8_t*)a + 3 * sizeof(void*)); }
inline void* arr_elem(void* a, size_t size, uintptr_t i) { return (uint8_t*)a + 4 * sizeof(void*) + size * i; }
bool g_crumbs = true;         // false: в длинных циклах не пишем хлебную крошку на каждый вызов
std::string g_guardPath;      // maps/_guard
std::string g_ctx;            // "карта/объект" для хлебных крошек

/** Пишет, что именно вызываем сейчас. Если игра упадёт, файл покажет последний шаг. */
void breadcrumb(void* m, void* obj) {
    if (!g_in_sync || !g_crumbs || g_guardPath.empty() || !m) return;
    FILE* f = fopen(g_guardPath.c_str(), "w");
    if (!f) return;
    void* k = obj ? obj_class(obj) : nullptr;
    fprintf(f, "%s::%s | %s", k ? class_name(k) : "static", method_name(m), g_ctx.c_str());
    fclose(f);
}

/** Вызов управляемого метода. ok=false при исключении (первые несколько пишем в лог). */
void* inv(void* m, void* obj, void** args = nullptr, bool* ok = nullptr) {
    void* exc = nullptr;
    void* r = nullptr;
    breadcrumb(m, obj);
    if (m) r = bearite_il2.runtime_invoke(m, obj, args, &exc);
    if (ok) *ok = m != nullptr && exc == nullptr;
    if (exc && g_exc_logged < 12) {
        ++g_exc_logged;
        void* k = obj_class(exc);
        logf_("исключение в управляемом методе: %s", k ? class_name(k) : "?");
    }
    return exc ? nullptr : r;
}

void* find_method_p0(void* klass, const char* name, int argc, const char* p0) {
    if (!klass) return nullptr;
    void* it = nullptr;
    while (void* m = class_methods(klass, &it)) {
        if (strcmp(method_name(m), name) != 0 || (int)method_pcount(m) != argc) continue;
        if (!p0) return m;
        void* k = class_from_type(method_param(m, 0));
        if (k && strcmp(class_name(k), p0) == 0) return m;
    }
    return nullptr;
}

/** Метод по имени и именам типов всех параметров (.ctor для конструкторов). */
void* find_method_types(void* klass, const char* name, std::initializer_list<const char*> types) {
    if (!klass) return nullptr;
    void* it = nullptr;
    while (void* m = class_methods(klass, &it)) {
        if (strcmp(method_name(m), name) != 0 || method_pcount(m) != types.size()) continue;
        bool ok = true;
        uint32_t i = 0;
        for (const char* t : types) {
            void* k = class_from_type(method_param(m, i++));
            if (!k || strcmp(class_name(k), t) != 0) { ok = false; break; }
        }
        if (ok) return m;
    }
    return nullptr;
}

void dump_class(const char* ns, const char* name) {
    void* k = bearite_find_class(ns, name);
    if (!k) {
        logf_("класса %s.%s нет в игре", ns, name);
        return;
    }
    std::string s;
    void* it = nullptr;
    int n = 0;
    while (void* m = class_methods(k, &it)) {
        if (n++ > 60) break;
        s += method_name(m);
        s += '/';
        s += std::to_string(method_pcount(m));
        s += ' ';
    }
    logf_("методы %s.%s: %s", ns, name, s.c_str());
    // поля (имя:тип) и вложенные типы с их константами (перечисления)
    auto cls_fields = sym<void* (*)(void*, void**)>("il2cpp_class_get_fields");
    auto cls_nested = sym<void* (*)(void*, void**)>("il2cpp_class_get_nested_types");
    auto fld_name = sym<const char* (*)(void*)>("il2cpp_field_get_name");
    auto fld_type = sym<void* (*)(void*)>("il2cpp_field_get_type");
    auto type_name = sym<const char* (*)(void*)>("il2cpp_type_get_name");
    auto cname = sym<const char* (*)(void*)>("il2cpp_class_get_name");
    auto dump_fields = [&](void* c, const std::string& head) {
        if (!cls_fields || !fld_name) return;
        std::string f; void* fi = nullptr; int cnt = 0;
        while (void* fl = cls_fields(c, &fi)) {
            if (cnt++ > 80) break;
            f += fld_name(fl);
            if (fld_type && type_name) { void* t = fld_type(fl); if (t) { f += ':'; f += type_name(t); } }
            f += ' ';
        }
        for (size_t pos = 0, part = 0; pos < f.size() && part < 8; pos += 300, ++part)
            logf_("%s%s: %s", head.c_str(), part ? " (прод.)" : "", f.substr(pos, 300).c_str());
    };
    dump_fields(k, std::string("поля ") + ns + "." + name);
    if (cls_nested && cname) {
        void* ni = nullptr;
        while (void* nc = cls_nested(k, &ni)) dump_fields(nc, std::string("вложенный ") + name + "/" + cname(nc));
    }
}

extern std::string g_mapsDir;
bool read_file(const std::string& path, std::vector<unsigned char>& out);
/** Названия методов по смещениям libil2cpp из прошлой аварии (лаунчер кладёт maps/_symoffs). */
void resolve_symoffs() {
    std::string path = g_mapsDir + "/_symoffs";
    std::vector<unsigned char> raw;
    if (access(path.c_str(), F_OK) != 0 || !read_file(path, raw)) return;
    remove(path.c_str());
    auto img_count = sym<size_t (*)(void*)>("il2cpp_image_get_class_count");
    auto img_class = sym<void* (*)(void*, size_t)>("il2cpp_image_get_class");
    auto asm_image = sym<void* (*)(void*)>("il2cpp_assembly_get_image");
    auto dom_get = sym<void* (*)()>("il2cpp_domain_get");
    auto dom_asms = sym<void** (*)(void*, size_t*)>("il2cpp_domain_get_assemblies");
    auto cls_ns = sym<const char* (*)(void*)>("il2cpp_class_get_namespace");
    void* anchor = (void*)sym<void* (*)()>("il2cpp_domain_get");
    Dl_info di{};
    if (!anchor || !dladdr(anchor, &di) || !di.dli_fbase || !img_count || !img_class || !asm_image || !dom_get || !dom_asms) { logf_("символы аварии: нет функций il2cpp"); return; }
    uintptr_t base = (uintptr_t)di.dli_fbase;
    struct Ent { uintptr_t addr; std::string name; };
    std::vector<Ent> tab;
    size_t na = 0; void** asms = dom_asms(dom_get(), &na);
    for (size_t i = 0; i < na && asms; ++i) {
        void* img = asm_image(asms[i]); if (!img) continue;
        size_t n = img_count(img);
        for (size_t c = 0; c < n; ++c) {
            void* k = img_class(img, c); if (!k) continue;
            const char* cn = class_name(k); if (!cn) continue;
            void* it = nullptr;
            while (void* m = class_methods(k, &it)) {
                uintptr_t a = *(uintptr_t*)m;   // MethodInfo::methodPointer
                if (a < base || a > base + 0x8000000) continue;
                tab.push_back({a, std::string(cls_ns ? cls_ns(k) : "") + "." + cn + "::" + method_name(m)});
            }
        }
    }
    std::sort(tab.begin(), tab.end(), [](const Ent& x, const Ent& y) { return x.addr < y.addr; });
    std::string t(raw.begin(), raw.end()); size_t pos = 0;
    logf_("символы аварии: методов в таблице %zu", tab.size());
    while (pos < t.size()) {
        size_t e = t.find('\n', pos); if (e == std::string::npos) e = t.size();
        std::string line = t.substr(pos, e - pos); pos = e + 1;
        if (line.empty()) continue;
        uintptr_t off = (uintptr_t)strtoul(line.c_str(), nullptr, 16), a = base + off;
        auto ub = std::upper_bound(tab.begin(), tab.end(), a, [](uintptr_t v, const Ent& x) { return v < x.addr; });
        if (ub == tab.begin()) { logf_("  il2cpp+0x%s: метод не найден", line.c_str()); continue; }
        --ub;
        logf_("  il2cpp+0x%s = %s (+0x%lx)", line.c_str(), ub->name.c_str(), (unsigned long)(a - ub->addr));
    }
}

/** Разведка экрана загрузки: имена классов игры про загрузку/переходы и методы самых похожих. Нужна, чтобы вызывать оригинальный экран загрузки игры. */
void scan_loading_screen() {
    auto img_count = sym<size_t (*)(void*)>("il2cpp_image_get_class_count");
    auto img_class = sym<void* (*)(void*, size_t)>("il2cpp_image_get_class");
    auto cls_ns = sym<const char* (*)(void*)>("il2cpp_class_get_namespace");
    auto asm_image = sym<void* (*)(void*)>("il2cpp_assembly_get_image");
    auto img_name = sym<const char* (*)(void*)>("il2cpp_image_get_name");
    auto dom_get = sym<void* (*)()>("il2cpp_domain_get");
    auto dom_asms = sym<void** (*)(void*, size_t*)>("il2cpp_domain_get_assemblies");
    if (!img_count || !img_class || !cls_ns || !dom_get || !dom_asms || !asm_image) return;
    size_t na = 0;
    void** asms = dom_asms(dom_get(), &na);
    std::string names;
    std::vector<std::pair<std::string, std::string>> top;
    for (size_t i = 0; i < na && asms; ++i) {
        void* img = asm_image(asms[i]);
        const char* iname = img ? (img_name ? img_name(img) : "?") : nullptr;
        if (!iname || strstr(iname, "Assembly-CSharp") == nullptr) continue;
        size_t n = img_count(img);
        for (size_t c = 0; c < n; ++c) {
            void* k = img_class(img, c);
            const char* nm = k ? class_name(k) : nullptr;
            if (!nm || strchr(nm, '<') || strchr(nm, '/')) continue;
            std::string low = nm;
            for (char& ch : low) ch = (char)tolower((unsigned char)ch);
            if (low.find("load") == std::string::npos && low.find("transition") == std::string::npos && low.find("curtain") == std::string::npos &&
                low.find("fade") == std::string::npos && low.find("scenechang") == std::string::npos && low.find("splash") == std::string::npos) continue;
            std::string ns = cls_ns(k) ? cls_ns(k) : "";
            names += (ns.empty() ? "" : ns + ".") + nm + " ";
            if (top.size() < 8 && (low.find("loading") != std::string::npos || low.find("loader") != std::string::npos || low.find("transition") != std::string::npos || low.find("curtain") != std::string::npos))
                top.push_back({ns, nm});
        }
    }
    size_t pos = 0;
    int part = 0;
    do { logf_("классы про загрузку%s: %s", part ? " (продолжение)" : "", names.substr(pos, 300).c_str()); pos += 300; ++part; } while (pos < names.size() && part < 10);
    for (auto& t : top) dump_class(t.first.c_str(), t.second.c_str());
}

/** Разведка: классы игры, в имени которых есть слова про уровни, запуск, переходы, окна. Пишет в лог методы и поля. */
void scan_classes(bool hiveOnly = false) {   // [HIVE-SCAN] hiveOnly: только классы про улей/мультиплеер (запускается само, лог остаётся коротким)
    auto img_count = sym<size_t (*)(void*)>("il2cpp_image_get_class_count");
    auto img_class = sym<void* (*)(void*, size_t)>("il2cpp_image_get_class");
    auto cls_ns = sym<const char* (*)(void*)>("il2cpp_class_get_namespace");
    auto cls_parent = sym<void* (*)(void*)>("il2cpp_class_get_parent");
    auto cls_fields = sym<void* (*)(void*, void**)>("il2cpp_class_get_fields");
    auto fld_name = sym<const char* (*)(void*)>("il2cpp_field_get_name");
    auto fld_type = sym<void* (*)(void*)>("il2cpp_field_get_type");
    auto type_name = sym<const char* (*)(void*)>("il2cpp_type_get_name");
    auto asm_image = sym<void* (*)(void*)>("il2cpp_assembly_get_image");
    auto img_name = sym<const char* (*)(void*)>("il2cpp_image_get_name");
    auto dom_get = sym<void* (*)()>("il2cpp_domain_get");
    auto dom_asms = sym<void** (*)(void*, size_t*)>("il2cpp_domain_get_assemblies");
    if (!img_count || !img_class || !cls_ns || !dom_get || !dom_asms || !asm_image) { logf_("разведка классов: нет функций il2cpp"); return; }
    static const char* hiveWords[] = {"hive", "multi", "network", "online", "coop", "vote", "launchplatform", "leveltransition", "teleporttrigger", "partysettings", "levelentrance", "levelname", "leveldata"};
    static const char* words[] = {"achiev", "trophy", "launch", "vote", "level", "transition", "fade", "loading", "scene", "portal", "popup",
                                  "dialog", "panel", "select", "travel", "teleport", "warp", "curtain", "wipe", "cutscene",
                                  "worldmap", "stage", "player", "pause", "ingamemenu", "gamemenu", "mainmenu",
                                  "health", "damage", "hp", "life", "lives", "death", "die", "invinc", "immort", "emote", "emoji", "gesture", "anim",
                                  "unlock", "lock", "save", "progress", "profile", "progression", "reward", "shop", "store", "purchase", "iap", "billing",
                                  "jump", "move", "motor", "kinematic", "character", "control", "input", "gravity", "physics", "camera", "mode", "gameplay", "cheat"};
    static const char* deep[] = {"PauseMenuManager", "PauseUI", "PauseManager", "PauseWindow", "PauseController", "GameManager", "LaunchPlatform", "VoteTrigger", "LevelStartUI", "LevelLoader", "LevelEntrance", "TranslateUI", "LevelData", "LevelTransitionTrigger",
                                  "PlayerHealth", "Health", "PlayerMovement", "PlayerController", "CharacterStats", "PlayerStats", "EmoteManager", "EmotesUI", "EmoteButton",
                                  "GameModes", "ModesUI", "GameModeManager", "SaveManager", "SaveData", "PlayerData", "ProgressManager", "UnlockManager", "UnlocksUI", "ShopUI", "CameraController", "ThirdPersonCamera", "KinematicCharacterMotor",
                                  "PlayerBearController", "EmoteManager", "BearEmoteController", "EmoteBehaviour", "PlayerShickaController", "PlayerSoundController", "CameraManager", "HubUnlockCinematic", "EmoteChest", "PhotoModeManager",
                                  "SaveGame", "SaveFile", "PlayerControllerBase", "CoinsManagerModule", "HiveSavedState", "GameManager"};
    size_t na = 0;
    void** asms = dom_asms(dom_get(), &na);
    int shown = 0;
    auto chunked = [&](const std::string& head, const std::string& body) {
        // длинные строки режем на куски, чтобы лог их не обрезал
        size_t pos = 0;
        int part = 0;
        do {
            std::string piece = body.substr(pos, 300);
            logf_("%s%s: %s", head.c_str(), part ? " (продолжение)" : "", piece.c_str());
            pos += 300; ++part;
        } while (pos < body.size() && part < 14);
    };
    for (size_t i = 0; i < na && asms; ++i) {
        void* img = asm_image(asms[i]);
        if (!img) continue;
        const char* iname = img_name ? img_name(img) : "?";
        if (!iname || strstr(iname, "Assembly-CSharp") == nullptr) continue;
        size_t n = img_count(img);
        logf_("разведка классов: сборка %s, классов %zu", iname, n);
        for (size_t c = 0; c < n && shown < 600; ++c) {
            void* k = img_class(img, c);
            if (!k) continue;
            const char* nm = class_name(k);
            if (!nm) continue;
            std::string low = nm;
            for (auto& ch : low) ch = (char)tolower((unsigned char)ch);
            bool hit = false, isDeep = false;
            if (hiveOnly) {
                for (auto w : hiveWords) if (low.find(w) != std::string::npos) { hit = true; isDeep = true; break; }
            } else {
                for (auto w : words) if (low.find(w) != std::string::npos) { hit = true; break; }
                for (auto dn : deep) if (strcmp(nm, dn) == 0) isDeep = true;
            }
            if (!hit && !isDeep) continue;
            if (nm[0] == '<') continue;
            ++shown;
            void* par = cls_parent ? cls_parent(k) : nullptr;
            std::string head = std::string("класс ") + (cls_ns ? cls_ns(k) : "") + "." + nm + " : " + (par ? class_name(par) : "-");
            std::string body;
            void* it = nullptr;
            int mc = 0;
            while (void* m = class_methods(k, &it)) {
                if (mc++ >= (isDeep ? 120 : 30)) { body += "…"; break; }
                body += method_name(m);
                if (isDeep && type_name && method_param) {
                    body += '(';
                    for (uint32_t pi = 0; pi < method_pcount(m); ++pi) {
                        void* pt = method_param(m, pi);
                        body += pt ? type_name(pt) : "?";
                        if (pi + 1 < method_pcount(m)) body += ',';
                    }
                    body += ')';
                } else {
                    body += '/';
                    body += std::to_string(method_pcount(m));
                }
                body += ' ';
            }
            if (cls_fields && fld_name && fld_type && type_name) {
                body += "| поля: ";
                void* fit = nullptr;
                int fc = 0;
                while (void* f = cls_fields(k, &fit)) {
                    if (fc++ >= (isDeep ? 90 : 14)) { body += "…"; break; }
                    void* ft = fld_type(f);
                    body += fld_name(f);
                    body += ':';
                    body += ft && type_name ? type_name(ft) : "?";
                    body += ' ';
                }
            }
            chunked(head, body);
        }
    }
    logf_("разведка классов: показано %d", shown);
}

std::string utf8(void* il2str) {
    std::string out;
    if (!il2str) return out;
    const uint16_t* c = str_chars(il2str);
    int n = str_len(il2str);
    for (int i = 0; i < n; ++i) {
        uint32_t u = c[i];
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < n) u = 0x10000 + ((u - 0xD800) << 10) + (c[++i] - 0xDC00);
        if (u < 0x80) out += (char)u;
        else if (u < 0x800) { out += (char)(0xC0 | (u >> 6)); out += (char)(0x80 | (u & 63)); }
        else if (u < 0x10000) { out += (char)(0xE0 | (u >> 12)); out += (char)(0x80 | ((u >> 6) & 63)); out += (char)(0x80 | (u & 63)); }
        else { out += (char)(0xF0 | (u >> 18)); out += (char)(0x80 | ((u >> 12) & 63)); out += (char)(0x80 | ((u >> 6) & 63)); out += (char)(0x80 | (u & 63)); }
    }
    return out;
}

// Методы Unity
struct Fns {
    void *create_primitive, *get_transform, *go_transform, *set_position, *set_scale, *set_euler, *get_position, *get_forward;
    void *cam_main, *set_name, *destroy, *get_active, *set_layer, *get_component, *get_material, *set_color,
        *collider_enabled, *get_scene, *scene_name;
    void *type_renderer, *type_collider;
    void* get_root;
    // текстуры
    void *tex2d, *set_main_tex, *set_main_tex_scale, *set_hideflags, *image_conv;
    // отдельный мир
    void *get_iid, *get_parent, *get_child_count, *get_gameobject, *find_tag, *find_obj, *find_objs, *find_objs_sorted, *find_all;
    void *rend_set_enabled, *rend_get_enabled, *col_get_enabled, *cam_set_flags, *cam_get_flags, *cam_set_bg, *cam_get_bg;
    void *type_cc, *type_kcm, *kcm_set_pos;
    void *instantiate, *get_local_scale, *get_lossy_scale, *get_layer, *load_scene;
    int load_arity;
    void *go_ctor_str, *set_active, *set_parent, *instantiate_parent, *destroy_imm;
    void *type_mono, *get_comps_children, *beh_get_enabled, *beh_set_enabled, *col_is_trigger;
    // диагностика и запасной путь для текстур
    void *mat_has_prop, *mat_set_tex, *mat_set_scale, *mat_get_shader, *get_name, *mat_get_main_tex, *shader_find,
        *rend_set_material, *mat_class, *mat_ctor_shader, *rend_bounds;
} F{};

struct V3 { float x, y, z; };
struct Col { float r, g, b, a; };

long long now_ms_fwd();

// ------------------------------------------------------------------ карты

struct Obj {
    std::string name, shape;
    float p[3] = {0, 0, 0}, s[3] = {1, 1, 1}, r[3] = {0, 0, 0};
    unsigned color = 0x8D5338;
    bool solid = true;
    std::string tex;
    float tile[2] = {1, 1};
    std::string dest;       // круг телепорта: "" = точка этой карты, "@exit" = выход из мира, иначе id карты
    float dp[3] = {0, 0, 0};
    bool clone = false;     // с bind: поставить копию платформы на месте круга, а не занимать оригинал
    std::string bind;       // имя родного объекта игры, который этот круг «занимает» (пусто = свой круг)
    std::string an;         // анимация: move, rotate, swing, pulse (пусто = нет)
    float ad3[3] = {0, 0, 0};  // параметры анимации (ax, ay, az)
    float aper = 2, adel = 0;  // период цикла и задержка, секунды
    struct Key { float t; float v[9]; int e; };
    std::vector<Key> keys;     // свои ключевые кадры (an == keys): t, x y z rx ry rz sx sy sz, плавность
    int km = 0;                // 0 по кругу, 1 туда-обратно, 2 один раз
    std::string tag;           // метка для модов
};

struct MapSpec {
    std::string id, name, scene;
    std::string cover, desc;  // обложка (id текстуры) и описание для окна уровня
    bool enabled = true;
    float off[3] = {0, 0, 0};
    float scale = 1;
    int layer = 0;
    bool world = false;
    unsigned sky = 0x87B8E8;
    float spawn[3] = {0, 2, 0};
    std::string goal;            // мини-игра: coins, finish, both или пусто
    int timer = 0;               // лимит времени, секунды (0 — нет)
    std::string winMsg, loseMsg;
    std::vector<Obj> objs;
};

/** То, что реально применено к объекту в сцене. */
struct Live {
    uintptr_t h = 0;  // GC-handle на GameObject, 0 = объекта нет
    std::string shape;
    bool solid = true;
    int layer = 0;
    std::string name;
    float pos[3] = {1e9f, 0, 0}, size[3] = {0, 0, 0}, rot[3] = {1e9f, 0, 0};
    unsigned color = 0xFFFFFFFF;
    std::string tex;
    float tile[2] = {0, 0};
    int tid = 0;  // instance id Transform объекта: по нему отличаем свои объекты от чужих
    // привязка к родному объекту игры
    uintptr_t nat = 0;                                  // handle на Transform родного круга
    std::vector<std::pair<uintptr_t, int>> natOff;      // что мы выключили у него: (handle, 0 = скрипт, 1 = триггер)
    long long natTry = 0;
    bool natHidden = false, natMiss = false, natClone = false;
    bool prop = false; float base[3] = {1, 1, 1};   // модель игры (shape «prop:имя»): родной размер, на который умножается размер объекта
    bool hidden = false;      // монета собрана: размер 0, объект остаётся
    bool nativeFull = false;  // копия платформы с родными скриптами: окно, анимацию и загрузку уровня ведёт сама игра
};

std::map<int, std::string> g_cloneWorld;  // instance id корня копии платформы → id мира, куда она ведёт

std::string g_mapsDir;
std::vector<MapSpec> g_specs;
std::map<std::string, std::vector<Live>> g_live;
std::string g_dirStamp = "?";
std::string g_scene;
bool g_dirty = true;
std::string g_status = "unknown";
std::string g_msg;
int g_liveCount = 0;
bool g_engineOk = false;
std::string g_worldWant;  // id карты-мира, которая должна быть активна ("" = нет)
std::string g_worldFile;  // мир, включённый переключателем в файлах
std::string g_pendingWorld;       // мир, который надо открыть после загрузки сцены-хозяина
std::string g_returnScene;        // откуда пришли в сцену-хозяина (туда вернёмся при выходе из мира)
bool g_wantRedirect = false;      // мир только что включили (переключатель/круг): можно перейти в сцену level_1
long long g_lastLoad = 0;
const char* const HOST_SCENE = "level_1";  // сцена, в которой строится любой мир: свежая, без хаба и его скриптов видимости
std::string g_worldRt;    // выбор круга телепорта: "" нет, "@exit" выйти из мира, иначе id мира

/** Мир из файлов: включённый и привязанный к этой сцене (или ни к какой). Мир со сценой level_1 открывается, когда игра сама загрузит уровень. */
void pick_world_file() {
    g_worldFile.clear();
    for (const auto& m : g_specs) if (m.world && m.enabled && (m.scene.empty() || m.scene == g_scene)) { g_worldFile = m.id; break; }
    static std::string lastLogged;
    std::string key = g_scene + "|" + g_worldFile;
    if (key != lastLogged) {
        lastLogged = key;
        std::string all;
        for (const auto& m : g_specs) if (m.world) all += " «" + m.name + "» (" + (m.enabled ? "вкл" : "выкл") + ", сцена: " + (m.scene.empty() ? "любая" : m.scene) + ")";
        logf_("сцена «%s»: мир из файлов = %s; миров всего:%s", g_scene.c_str(), g_worldFile.empty() ? "нет" : g_worldFile.c_str(), all.empty() ? " нет" : all.c_str());
    }
}

void refresh_world_want() {
    std::string w = g_worldRt == "@exit" ? "" : !g_worldRt.empty() ? g_worldRt : g_worldFile;
    if (w != g_worldWant) { g_worldWant = w; g_dirty = true; }
}

float num(const std::string& s, float d) {
    char* e = nullptr;
    double v = strtod(s.c_str(), &e);
    return e && e != s.c_str() ? (float)v : d;
}

std::vector<std::string> split_tab(const std::string& s) {
    std::vector<std::string> out;
    size_t st = 0;
    while (true) {
        size_t p = s.find('\t', st);
        if (p == std::string::npos) { out.push_back(s.substr(st)); break; }
        out.push_back(s.substr(st, p - st));
        st = p + 1;
    }
    return out;
}

bool parse_map(const std::string& id, const std::string& path, MapSpec& m) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;
    m.id = id;
    m.name = id;
    static char line[16384];
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        if (l.empty()) continue;
        if (l.compare(0, 2, "O\t") == 0) {
            auto p = split_tab(l);
            if (p.size() < 14) continue;
            Obj o;
            o.name = p[1];
            o.shape = p[2];
            for (int i = 0; i < 3; ++i) { o.p[i] = num(p[3 + i], 0); o.s[i] = num(p[6 + i], 1); o.r[i] = num(p[9 + i], 0); }
            o.color = (unsigned)strtoul(p[12].c_str(), nullptr, 16) & 0xFFFFFF;
            o.solid = p[13] == "1";
            if (p.size() > 14) o.tex = p[14];
            if (p.size() > 16) { o.tile[0] = num(p[15], 1); o.tile[1] = num(p[16], 1); }
            if (p.size() > 17) o.dest = p[17];
            if (p.size() > 20) for (int i = 0; i < 3; ++i) o.dp[i] = num(p[18 + i], 0);
            if (p.size() > 21) o.bind = p[21];
            if (p.size() > 22) o.clone = p[22] == "1";
            if (p.size() > 23) o.an = p[23];
            if (p.size() > 26) for (int i = 0; i < 3; ++i) o.ad3[i] = num(p[24 + i], 0);
            if (p.size() > 27) o.aper = num(p[27], 2);
            if (p.size() > 28) o.adel = num(p[28], 0);
            if (o.aper < 0.2f) o.aper = 0.2f;
            if (p.size() > 29 && !p[29].empty()) {
                size_t pos = 0;
                const std::string& kf = p[29];
                while (pos < kf.size() && o.keys.size() < 60) {
                    size_t e = kf.find(';', pos);
                    if (e == std::string::npos) e = kf.size();
                    std::string part = kf.substr(pos, e - pos);
                    pos = e + 1;
                    std::vector<std::string> f;
                    size_t q = 0;
                    while (true) { size_t b = part.find('|', q); if (b == std::string::npos) { f.push_back(part.substr(q)); break; } f.push_back(part.substr(q, b - q)); q = b + 1; }
                    if (f.size() < 11) continue;
                    Obj::Key k;
                    k.t = num(f[0], 0);
                    for (int i = 0; i < 9; ++i) k.v[i] = num(f[1 + i], 0);
                    k.e = atoi(f[10].c_str());
                    o.keys.push_back(k);
                }
                std::sort(o.keys.begin(), o.keys.end(), [](const Obj::Key& a, const Obj::Key& b) { return a.t < b.t; });
            }
            if (p.size() > 30) o.km = atoi(p[30].c_str());
            if (p.size() > 31) o.tag = p[31];
            m.objs.push_back(o);
            continue;
        }
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (k == "name") m.name = v;
        else if (k == "enabled") m.enabled = v == "1" || v == "true";
        else if (k == "scene") m.scene = v;
        else if (k == "cover") m.cover = v;
        else if (k == "desc") m.desc = v;
        else if (k == "ox") m.off[0] = num(v, 0);
        else if (k == "oy") m.off[1] = num(v, 0);
        else if (k == "oz") m.off[2] = num(v, 0);
        else if (k == "scale") m.scale = num(v, 1);
        else if (k == "layer") m.layer = atoi(v.c_str());
        else if (k == "world") m.world = v == "1" || v == "true";
        else if (k == "sky") m.sky = (unsigned)strtoul(v.c_str(), nullptr, 16) & 0xFFFFFF;
        else if (k == "spx") m.spawn[0] = num(v, 0);
        else if (k == "spy") m.spawn[1] = num(v, 2);
        else if (k == "spz") m.spawn[2] = num(v, 0);
        else if (k == "goal") m.goal = (v == "coins" || v == "finish" || v == "both") ? v : "";
        else if (k == "timer") m.timer = atoi(v.c_str());
        else if (k == "win") m.winMsg = v;
        else if (k == "lose") m.loseMsg = v;
    }
    fclose(f);
    if (m.scale < 0.01f) m.scale = 0.01f;
    return true;
}

/** Перечитывает папку карт, если файлы изменились. */
void reload_maps() {
    DIR* d = opendir(g_mapsDir.c_str());
    if (!d) return;
    std::vector<std::string> names;
    std::string stamp;
    while (dirent* e = readdir(d)) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".map") != 0 || e->d_name[0] == '.') continue;
        struct stat st;
        std::string path = g_mapsDir + "/" + e->d_name;
        if (stat(path.c_str(), &st) != 0) continue;
        names.push_back(e->d_name);
        stamp += e->d_name;
        stamp += ':' + std::to_string((long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec) + ':' +
                 std::to_string((long long)st.st_size) + ';';
    }
    closedir(d);
    if (stamp == g_dirStamp) return;
    g_dirStamp = stamp;
    std::vector<MapSpec> specs;
    for (const auto& n : names) {
        MapSpec m;
        if (parse_map(n.substr(0, n.size() - 4), g_mapsDir + "/" + n, m)) specs.push_back(std::move(m));
    }
    g_specs = std::move(specs);
    {
        std::string before = g_worldFile;
        pick_world_file();
        if (!g_worldFile.empty() && g_worldFile != before) g_wantRedirect = true;
    }
    g_worldRt.clear();  // карты правили: выбор круга телепорта сбрасывается
    refresh_world_want();
    g_dirty = true;
}

// ------------------------------------------------------------- объекты в сцене

void* target(uintptr_t h) { return h ? gch_target(h) : nullptr; }

/** Показывает или прячет собственный диск круга (когда его место занимает родная платформа). */
void set_disc(Live& L, bool visible) {
    void* go = L.h ? target(L.h) : nullptr;
    if (!go || !F.type_renderer || !F.get_component || !F.rend_set_enabled) return;
    void* b[1] = {F.type_renderer};
    void* rend = inv(F.get_component, go, b);
    if (!rend) return;
    uint8_t on = visible ? 1 : 0;
    void* c[1] = {&on};
    inv(F.rend_set_enabled, rend, c);
    L.natHidden = !visible;
}

int inst_id(void* o);
void release_native(Live& L, bool restore) {
    for (auto& e : L.natOff) {
        if (restore) {
            void* o = target(e.first);
            void* fn = e.second == 0 ? F.beh_set_enabled : F.collider_enabled;
            if (o && fn) { uint8_t on = 1; void* a[1] = {&on}; inv(fn, o, a); }
        }
        gch_free(e.first);
    }
    L.natOff.clear();
    if (L.nat) {
        if (L.natClone && restore && F.destroy && F.get_gameobject) {  // копию платформы убираем вместе с картой
            void* tr = target(L.nat);
            if (tr) g_cloneWorld.erase(inst_id(tr));
            void* go = tr ? inv(F.get_gameobject, tr) : nullptr;
            if (go) { void* a[1] = {go}; inv(F.destroy, nullptr, a); }
        }
        gch_free(L.nat);
        L.nat = 0;
    }
    L.natClone = false;
    L.nativeFull = false;
    if (L.natHidden && restore) set_disc(L, true);
    L.natHidden = false;
}

void destroy_live(Live& L) {
    if (!L.h) return;
    release_native(L, true);  // копию платформы убираем и возвращаем диск, пока объект ещё жив
    void* go = target(L.h);
    if (go && F.destroy) {
        void* a[1] = {go};
        inv(F.destroy, nullptr, a);
    }
    gch_free(L.h);
    L = Live();
    if (g_liveCount > 0) --g_liveCount;
}

void drop_live(Live& L) {  // объект уже уничтожен Unity (смена сцены): только освобождаем handle
    release_native(L, false);
    if (L.h) { gch_free(L.h); if (g_liveCount > 0) --g_liveCount; }
    L = Live();
}


int inst_id(void* o) {
    if (!o || !F.get_iid) return 0;
    void* r = inv(F.get_iid, o);
    return r ? *(const int*)obj_unbox(r) : 0;
}

// ------------------------------------------------------------------ текстуры

std::map<std::string, uintptr_t> g_tex;  // id -> handle (0 = не удалось загрузить)

void* byte_array(const unsigned char* data, size_t n) {
    static void* byteK = nullptr;
    if (!byteK && get_corlib && bearite_il2.class_from_name) byteK = bearite_il2.class_from_name(get_corlib(), "System", "Byte");
    if (!byteK) byteK = bearite_find_class("System", "Byte");
    if (!byteK || !arr_new) return nullptr;
    void* arr = arr_new(byteK, n);
    if (!arr) return nullptr;
    memcpy(arr_elem(arr, 1, 0), data, n);
    return arr;
}

bool read_file(const std::string& path, std::vector<unsigned char>& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 64 * 1024 * 1024) { fclose(f); return false; }
    out.resize((size_t)n);
    bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

/** Создаёт Texture2D из maps/textures/<id>.tex (сырой RGBA32). Если нет нужных методов, пробует PNG через ImageConversion. */
void* make_texture(const std::string& id) {
    void* k = F.tex2d;
    if (!k || !obj_new) { logf_("текстуры недоступны: нет Texture2D или il2cpp_object_new"); return nullptr; }
    std::vector<unsigned char> raw;
    if (!read_file(g_mapsDir + "/textures/" + id + ".tex", raw) || raw.size() < 8) { logf_("текстура %s: файл не найден", id.c_str()); return nullptr; }
    int w = 0, h = 0;
    memcpy(&w, raw.data(), 4);
    memcpy(&h, raw.data() + 4, 4);
    if (w < 1 || h < 1 || w > 4096 || h > 4096 || raw.size() != (size_t)8 + (size_t)w * h * 4) { logf_("текстура %s: повреждённый файл", id.c_str()); return nullptr; }
    const unsigned char* px = raw.data() + 8;
    size_t pxn = (size_t)w * h * 4;

    void* tex = obj_new(k);
    if (!tex) return nullptr;
    bool ok = false;
    int fmt = 4;      // TextureFormat.RGBA32
    uint8_t mip = 0;  // без мипов: LoadRawTextureData ждёт ровно w*h*4 байт
    if (void* c4 = find_method_types(k, ".ctor", {"Int32", "Int32", "TextureFormat", "Boolean"})) {
        void* a[4] = {&w, &h, &fmt, &mip};
        inv(c4, tex, a, &ok);
    } else if (void* c2 = find_method_types(k, ".ctor", {"Int32", "Int32"})) {
        void* a[2] = {&w, &h};
        inv(c2, tex, a, &ok);
    }
    if (!ok) { logf_("текстура %s: не создался Texture2D", id.c_str()); return nullptr; }

    bool loaded = false;
    const char* how = "";
    if (void* m = find_method_types(k, "LoadRawTextureData", {"Byte[]"})) {
        if (void* arr = byte_array(px, pxn)) { void* a[1] = {arr}; inv(m, tex, a, &loaded); how = "LoadRawTextureData(byte[])"; }
    }
    if (!loaded) if (void* m = find_method_types(k, "LoadRawTextureData", {"IntPtr", "Int32"})) {
        const void* ptr = px;
        int n = (int)pxn;
        void* a[2] = {&ptr, &n};
        inv(m, tex, a, &loaded);
        how = "LoadRawTextureData(IntPtr)";
    }
    if (!loaded) {
        std::vector<unsigned char> png;
        void* ic = F.image_conv;
        void* m = ic ? find_method_types(ic, "LoadImage", {"Texture2D", "Byte[]"}) : nullptr;
        if (m && read_file(g_mapsDir + "/textures/" + id + ".png", png)) {
            if (void* arr = byte_array(png.data(), png.size())) {
                void* a[2] = {tex, arr};
                void* r = inv(m, nullptr, a, &loaded);
                if (loaded && r) loaded = *(const uint8_t*)obj_unbox(r) != 0;
                how = "ImageConversion.LoadImage";
            }
        }
    }
    if (!loaded) { logf_("текстура %s: в игре нет методов загрузки пикселей", id.c_str()); return nullptr; }
    bool applied = false;
    if (void* ap = find_method_types(k, "Apply", {"Boolean", "Boolean"})) {
        uint8_t a1 = 0, a2 = 0;
        void* a[2] = {&a1, &a2};
        inv(ap, tex, a, &applied);
    } else if (void* ap1 = find_method_types(k, "Apply", {"Boolean"})) {
        uint8_t a1 = 0;
        void* a[1] = {&a1};
        inv(ap1, tex, a, &applied);
    } else if (void* ap0 = bearite_il2.class_get_method_from_name(k, "Apply", 0)) {
        inv(ap0, tex, nullptr, &applied);
    }
    if (F.set_hideflags) { int hf = 61; void* a[1] = {&hf}; inv(F.set_hideflags, tex, a); }  // HideAndDontSave: не выгружать при смене сцены
    {
        unsigned long long sr = 0, sg = 0, sb = 0, sa = 0;
        size_t cnt = (size_t)w * h;
        for (size_t i = 0; i < cnt; ++i) { sr += px[i * 4]; sg += px[i * 4 + 1]; sb += px[i * 4 + 2]; sa += px[i * 4 + 3]; }
        logf_("текстура %s загружена (%dx%d, %s, Apply %s), средний цвет RGBA %llu %llu %llu %llu", id.c_str(), w, h, how, applied ? "ok" : "нет",
              sr / cnt, sg / cnt, sb / cnt, sa / cnt);
    }
    return tex;
}

void* get_texture(const std::string& id) {
    auto it = g_tex.find(id);
    if (it != g_tex.end()) return it->second ? target(it->second) : nullptr;
    void* t = make_texture(id);
    g_tex[id] = t ? gch_new(t, 0) : 0;
    return t;
}

void drop_textures() {
    for (auto& kv : g_tex) if (kv.second) gch_free(kv.second);
    g_tex.clear();
}

bool mat_has(void* mat, const char* name) {
    if (!F.mat_has_prop) return false;
    void* a[1] = {bearite_il2.string_new(name)};
    void* r = inv(F.mat_has_prop, mat, a);
    return r && *(const uint8_t*)obj_unbox(r) != 0;
}

void mat_set_tex_named(void* mat, const char* name, void* tx, const Obj& o) {
    if (!F.mat_set_tex) return;
    void* a[2] = {bearite_il2.string_new(name), tx};
    inv(F.mat_set_tex, mat, a);
    if (tx && F.mat_set_scale) {
        struct { float x, y; } v{o.tile[0], o.tile[1]};
        void* c[2] = {bearite_il2.string_new(name), &v};
        inv(F.mat_set_scale, mat, c);
    }
}

std::string shader_name(void* mat) {
    void* sh = F.mat_get_shader ? inv(F.mat_get_shader, mat) : nullptr;
    void* nm = sh && F.get_name ? inv(F.get_name, sh) : nullptr;
    return nm ? utf8(nm) : "?";
}

/** У материала примитива нет слота под текстуру: делаем свой материал на любом подходящем шейдере игры. */
void* texture_material(void* rend, const Obj& o) {
    static const char* names[] = {"Universal Render Pipeline/Lit", "Universal Render Pipeline/Simple Lit", "Universal Render Pipeline/Unlit",
                                  "Standard", "Unlit/Texture", "Mobile/Diffuse", "Legacy Shaders/Diffuse", "Sprites/Default"};
    if (!F.shader_find || !F.mat_class || !F.mat_ctor_shader || !F.rend_set_material || !obj_new) return nullptr;
    for (const char* n : names) {
        void* a[1] = {bearite_il2.string_new(n)};
        void* sh = inv(F.shader_find, nullptr, a);
        if (!sh) continue;
        void* m = obj_new(F.mat_class);
        bool ok = false;
        void* b[1] = {sh};
        inv(F.mat_ctor_shader, m, b, &ok);
        if (!ok || !(mat_has(m, "_BaseMap") || mat_has(m, "_MainTex"))) continue;
        Col c{((o.color >> 16) & 255) / 255.f, ((o.color >> 8) & 255) / 255.f, (o.color & 255) / 255.f, 1.f};
        void* d[1] = {&c};
        if (F.set_color) inv(F.set_color, m, d);
        void* e[1] = {m};
        inv(F.rend_set_material, rend, e);
        logf_("материал с текстурой: свой на шейдере «%s»", n);
        return m;
    }
    logf_("не нашёл шейдер с текстурой среди известных, текстуры на этом материале не видны");
    return nullptr;
}

void apply_texture(Live& L, void* go, const Obj& o) {
    L.tex = o.tex;
    L.tile[0] = o.tile[0];
    L.tile[1] = o.tile[1];
    if (!F.get_component || !F.get_material || !F.type_renderer || !F.set_main_tex) return;
    void* b[1] = {F.type_renderer};
    void* rend = inv(F.get_component, go, b);
    void* mat = rend ? inv(F.get_material, rend) : nullptr;
    if (!mat) return;
    void* tx = o.tex.empty() ? nullptr : get_texture(o.tex);
    if (!o.tex.empty() && !tx) return;  // не загрузилась: повторять при каждом тике не будем
    bool hb = mat_has(mat, "_BaseMap"), hm = mat_has(mat, "_MainTex");
    static bool logged = false;
    if (!logged) {
        logged = true;
        logf_("материал примитива: шейдер «%s», _BaseMap=%d _MainTex=%d", shader_name(mat).c_str(), hb, hm);
    }
    if (tx && !hb && !hm) {
        void* nm = texture_material(rend, o);
        if (nm) { mat = nm; hb = mat_has(mat, "_BaseMap"); hm = mat_has(mat, "_MainTex"); }
    }
    void* a[1] = {tx};
    inv(F.set_main_tex, mat, a);
    if (tx && F.set_main_tex_scale) {
        struct { float x, y; } v{o.tile[0], o.tile[1]};
        void* c[1] = {&v};
        inv(F.set_main_tex_scale, mat, c);
    }
    // на всякий случай задаём слоты явно: mainTexture указывает на один из них, но не у всех шейдеров
    if (hb) mat_set_tex_named(mat, "_BaseMap", tx, o);
    if (hm) mat_set_tex_named(mat, "_MainTex", tx, o);
    static int checks = 0;
    if (tx && checks < 3 && F.mat_get_main_tex) {
        ++checks;
        void* back = inv(F.mat_get_main_tex, mat);
        logf_("текстура %s на объекте: mainTexture после установки %s (_BaseMap=%d _MainTex=%d)", o.tex.c_str(), back ? "задана" : "ПУСТО", hb, hm);
    }
}

int primitive_id(const std::string& s) {
    // UnityEngine.PrimitiveType: Sphere=0, Capsule=1, Cylinder=2, Cube=3, Plane=4, Quad=5
    if (s == "sphere") return 0;
    if (s == "capsule") return 1;
    if (s == "cylinder" || s == "portal" || s == "coin" || s == "finish") return 2;  // круг телепорта: плоский цилиндр
    if (s == "plane") return 4;
    return 3;
}

void* type_of(const char* ns, const char* name);
void* goClass_();

/** Модель сообщества: меш из maps/props/<id>.mesh ставится в MeshFilter примитива (куб), остальное (материал, текстуру) делает обычный путь объекта. */
bool apply_custom_mesh(void* go, const std::string& id) {
    std::vector<unsigned char> raw;
    if (!read_file(g_mapsDir + "/props/" + id + ".mesh", raw) || raw.size() < 8) { logf_("проп сообщества %s: файл не найден", id.c_str()); return false; }
    int nv = 0, ni = 0;
    memcpy(&nv, raw.data(), 4); memcpy(&ni, raw.data() + 4, 4);
    if (nv < 3 || nv > 65535 || ni < 3 || ni > 600000 || raw.size() != (size_t)8 + (size_t)nv * 20 + (size_t)ni * 4) { logf_("проп сообщества %s: повреждённый файл", id.c_str()); return false; }
    void* meshK = bearite_find_class("UnityEngine", "Mesh");
    void* v3K = bearite_find_class("UnityEngine", "Vector3");
    void* v2K = bearite_find_class("UnityEngine", "Vector2");
    void* i32K = bearite_find_class("System", "Int32");
    void* mfK = bearite_find_class("UnityEngine", "MeshFilter");
    void* tMF = type_of("UnityEngine", "MeshFilter");
    if (!meshK || !v3K || !v2K || !i32K || !mfK || !tMF || !arr_new || !obj_new || !F.get_component) { logf_("проп сообщества: в игре нет нужных классов"); return false; }
    auto M = [&](void* k, const char* n, int argc) { return bearite_il2.class_get_method_from_name(k, n, argc); };
    void* ctor = M(meshK, ".ctor", 0); void* sv = M(meshK, "set_vertices", 1); void* su = M(meshK, "set_uv", 1); void* st = M(meshK, "set_triangles", 1);
    void* rn = M(meshK, "RecalculateNormals", 0); void* rb = M(meshK, "RecalculateBounds", 0); void* smf = M(mfK, "set_sharedMesh", 1);
    if (!ctor || !sv || !su || !st || !smf) { logf_("проп сообщества: нет методов Mesh (ctor=%d v=%d uv=%d tri=%d mf=%d)", ctor != 0, sv != 0, su != 0, st != 0, smf != 0); return false; }
    void* mesh = obj_new(meshK);
    if (!mesh) return false;
    bool ok = false;
    inv(ctor, mesh, nullptr, &ok);
    if (!ok) return false;
    void* av = arr_new(v3K, nv); void* au = arr_new(v2K, nv); void* ai = arr_new(i32K, ni);
    if (!av || !au || !ai) return false;
    memcpy(arr_elem(av, 12, 0), raw.data() + 8, (size_t)nv * 12);
    memcpy(arr_elem(au, 8, 0), raw.data() + 8 + (size_t)nv * 12, (size_t)nv * 8);
    memcpy(arr_elem(ai, 4, 0), raw.data() + 8 + (size_t)nv * 20, (size_t)ni * 4);
    { void* a[1] = {av}; inv(sv, mesh, a); }
    { void* a[1] = {au}; inv(su, mesh, a); }
    { void* a[1] = {ai}; inv(st, mesh, a); }
    if (rn) inv(rn, mesh, nullptr);
    if (rb) inv(rb, mesh, nullptr);
    void* ga[1] = {tMF};
    void* mf = inv(F.get_component, go, ga);
    if (!mf) { logf_("проп сообщества %s: у примитива нет MeshFilter", id.c_str()); return false; }
    void* a[1] = {mesh};
    inv(smf, mf, a);
    // твёрдая форма: вместо коробки куба — коллайдер по самому мешу (если класс не вырезан из сборки, остаётся коробка)
    {
        void* mcK = bearite_find_class("UnityEngine", "MeshCollider");
        void* tMC = type_of("UnityEngine", "MeshCollider");
        void* gk = goClass_();
        void* addC = gk ? find_method_p0(gk, "AddComponent", 1, "Type") : nullptr;
        void* setMesh = mcK ? M(mcK, "set_sharedMesh", 1) : nullptr;
        if (mcK && tMC && addC && setMesh) {
            void* tBox = type_of("UnityEngine", "BoxCollider");
            void* ta[1] = {tMC};
            void* mc = inv(addC, go, ta);
            if (mc) {
                void* ma[1] = {mesh};
                inv(setMesh, mc, ma);
                if (tBox && F.destroy_imm) { void* ba[1] = {tBox}; if (void* box = inv(F.get_component, go, ba)) { void* da[1] = {box}; bool ok2 = false; inv(F.destroy_imm, nullptr, da, &ok2); } }
            }
        } else logf_("проп сообщества: MeshCollider недоступен, остаётся коробка");
    }
    logf_("проп сообщества «%s» создан (%d вершин, %d треугольников)", id.c_str(), nv, ni / 3);
    return true;
}

void* make_prop(const std::string& name, float* base);
std::map<std::string, long long> g_propTry;

bool create_live(Live& L, const Obj& o, const MapSpec& m, const std::string& fullName) {
    void* go = nullptr;
    bool isProp = o.shape.rfind("prop:", 0) == 0;
    if (isProp) {
        timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        long long now = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        long long& last = g_propTry[o.shape];
        if (last && now - last < 3000) return false;   // поиск по сцене дорогой: повторяем раз в 3 секунды
        last = now;
        go = make_prop(o.shape.substr(5), L.base);
        if (!go) return false;
        L.prop = true;
    } else {
        int t = primitive_id(o.shape);
        void* a[1] = {&t};
        bool ok = false;
        go = inv(F.create_primitive, nullptr, a, &ok);
        if (!go) return false;
        L.prop = false;
        if (o.shape.rfind("cprop:", 0) == 0) apply_custom_mesh(go, o.shape.substr(6));
    }
    L.h = gch_new(go, 0);
    ++g_liveCount;
    L.shape = o.shape;
    L.solid = o.solid && o.shape != "portal";
    L.layer = m.layer;
    L.name = "";
    L.pos[0] = 1e9f; L.rot[0] = 1e9f; L.size[0] = 0;
    L.color = 0xFFFFFFFF;
    L.tex.clear();
    L.tile[0] = L.tile[1] = 0;
    L.tid = 0;
    if (F.set_layer) { int ly = m.layer; void* b[1] = {&ly}; inv(F.set_layer, go, b); }
    if (!isProp && (!o.solid || o.shape == "portal") && F.type_collider && F.get_component && F.collider_enabled) {
        void* b[1] = {F.type_collider};
        void* col = inv(F.get_component, go, b);
        if (col) { uint8_t off = 0; void* c[1] = {&off}; inv(F.collider_enabled, col, c); }
    }
    (void)fullName;
    if (F.go_transform) L.tid = inst_id(inv(F.go_transform, go));
    return true;
}

/** Анимация объекта от общего «настенного» времени (у всех игроков комнаты фаза одинаковая). Формулы совпадают с MapAnim.kt. */
void anim_eval(const Obj& o, float* p, float* r, float* s) {
    if (o.an.empty()) return;
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    double t = (double)ts.tv_sec + ts.tv_nsec / 1e9;
    double per = o.aper < 0.2f ? 0.2 : o.aper;
    double dt = t - o.adel;
    if (o.an == "keys") {
        if (o.keys.empty()) return;
        double D = o.aper, lt;
        if (dt <= 0) lt = 0;
        else if (o.km == 2) lt = dt < D ? dt : D;
        else if (o.km == 1) { double m = fmod(dt, 2 * D); lt = m <= D ? m : 2 * D - m; }
        else lt = fmod(dt, D);
        const auto& K = o.keys;
        float v[9];
        if (K.size() == 1 || lt <= K[0].t) memcpy(v, K[0].v, sizeof v);
        else if (lt >= K.back().t) memcpy(v, K.back().v, sizeof v);
        else {
            size_t i = 0;
            while (i + 1 < K.size() && K[i + 1].t <= lt) ++i;
            const auto& a = K[i]; const auto& b = K[i + 1];
            double span = b.t - a.t;
            double u = span < 1e-6 ? 1.0 : (lt - a.t) / span;
            if (a.e == 2) u = 0; else if (a.e != 0) u = u * u * (3 - 2 * u);
            for (int k = 0; k < 9; ++k) v[k] = (float)(a.v[k] + (b.v[k] - a.v[k]) * u);
        }
        for (int k = 0; k < 3; ++k) { p[k] = v[k]; r[k] = v[3 + k]; s[k] = v[6 + k]; }
        return;
    }
    double ph = fmod(fmod(dt, per) + per, per) / per;
    const double TAU = 6.283185307179586;
    if (o.an == "move") {
        double k = 0.5 - 0.5 * cos(TAU * ph);
        for (int i = 0; i < 3; ++i) p[i] += (float)(o.ad3[i] * k);
    } else if (o.an == "rotate") {
        for (int i = 0; i < 3; ++i) r[i] += (float)fmod(o.ad3[i] * dt, 360.0);
    } else if (o.an == "swing") {
        double k = sin(TAU * ph);
        for (int i = 0; i < 3; ++i) r[i] += (float)(o.ad3[i] * k);
    } else if (o.an == "pulse") {
        double k = 1 + o.ad3[0] * sin(TAU * ph);
        for (int i = 0; i < 3; ++i) s[i] *= (float)k;
    }
}

void apply_live(Live& L, const Obj& o, const MapSpec& m, const std::string& fullName) {
    void* go = target(L.h);
    if (!go) return;
    if (L.name != fullName && F.set_name) {
        void* a[1] = {bearite_il2.string_new(fullName.c_str())};
        inv(F.set_name, go, a);
        L.name = fullName;
    }
    void* tr = inv(F.go_transform, go);  // у GameObject свой get_transform, не Component'ский
    if (!tr) return;
    float lp[3] = {o.p[0], o.p[1], o.p[2]}, ls[3] = {o.s[0], o.s[1], o.s[2]}, lr[3] = {o.r[0], o.r[1], o.r[2]};
    anim_eval(o, lp, lr, ls);
    V3 pos{m.off[0] + m.scale * lp[0], m.off[1] + m.scale * lp[1], m.off[2] + m.scale * lp[2]};
    V3 size{m.scale * ls[0], m.scale * ls[1], m.scale * ls[2]};
    if (L.prop) size = V3{ls[0] * L.base[0], ls[1] * L.base[1], ls[2] * L.base[2]};   // s=1 — родной размер модели, масштаб карты не применяем
    if (L.hidden) size = V3{0.0001f, 0.0001f, 0.0001f};
    V3 rot{lr[0], lr[1], lr[2]};
    if (memcmp(L.pos, &pos, sizeof pos) != 0) {
        void* a[1] = {&pos};
        inv(F.set_position, tr, a);
        memcpy(L.pos, &pos, sizeof pos);
        if (L.natClone && L.nat) if (void* ct = target(L.nat)) inv(F.set_position, ct, a);
    }
    if (memcmp(L.size, &size, sizeof size) != 0) { void* a[1] = {&size}; inv(F.set_scale, tr, a); memcpy(L.size, &size, sizeof size); }
    if (memcmp(L.rot, &rot, sizeof rot) != 0) { void* a[1] = {&rot}; inv(F.set_euler, tr, a); memcpy(L.rot, &rot, sizeof rot); }
    if (L.prop) return;   // у модели игры свои материалы: цвет и текстуру не трогаем
    unsigned eff = o.tex.empty() ? o.color : 0xFFFFFFu;  // с текстурой цвет не красит её (иначе картинка тонет в коричневом)
    if (L.color != eff && F.type_renderer && F.get_component && F.get_material && F.set_color) {
        void* b[1] = {F.type_renderer};
        void* rend = inv(F.get_component, go, b);
        void* mat = rend ? inv(F.get_material, rend) : nullptr;
        if (mat) {
            Col c{((eff >> 16) & 255) / 255.f, ((eff >> 8) & 255) / 255.f, (eff & 255) / 255.f, 1.f};
            void* a[1] = {&c};
            inv(F.set_color, mat, a);
            L.color = eff;
        }
    }
    if (L.nat && !L.natHidden) set_disc(L, false);  // свой диск не нужен, пока на его месте родная платформа или её копия
    if (L.tex != o.tex || (!o.tex.empty() && (L.tile[0] != o.tile[0] || L.tile[1] != o.tile[1]))) apply_texture(L, go, o);
}

/** Приводит объекты в сцене в соответствие с картами. */
void sync_all() {
    g_in_sync = true;
    // карты, которых больше нет в файлах
    for (auto it = g_live.begin(); it != g_live.end();) {
        bool found = false;
        for (const auto& s : g_specs) if (s.id == it->first) { found = true; break; }
        if (!found) {
            for (auto& L : it->second) destroy_live(L);
            it = g_live.erase(it);
        } else ++it;
    }
    for (const auto& m : g_specs) {
        auto& live = g_live[m.id];
        bool want = g_engineOk &&
                    (m.world ? m.id == g_worldWant : (m.enabled && g_worldWant.empty() && (m.scene.empty() || m.scene == g_scene)));
        if (!want) {
            for (auto& L : live) destroy_live(L);
            live.clear();
            continue;
        }
        while (live.size() > m.objs.size()) { destroy_live(live.back()); live.pop_back(); }
        live.resize(m.objs.size());
        for (size_t i = 0; i < m.objs.size(); ++i) {
            const Obj& o = m.objs[i];
            Live& L = live[i];
            if (L.h && (L.shape != o.shape || L.solid != (o.solid && o.shape != "portal") || L.layer != m.layer)) destroy_live(L);
            g_ctx = m.id + " объект " + std::to_string(i + 1);
            std::string full = "Bearite/" + m.name + "/" + (o.name.empty() ? std::to_string(i + 1) : o.name);
            if (!L.h && !create_live(L, o, m, full)) {
                g_status = "error";
                g_msg = "не удалось создать объект (см. вкладку «Лог»)";
                continue;
            }
            apply_live(L, o, m, full);
        }
    }
}

/** Двигает анимированные объекты (каждый кадр, но не чаще ~60 раз в секунду). */
void anim_tick(long long now) {
    static long long last = 0;
    if (now - last < 7) return;
    last = now;
    for (const auto& m : g_specs) {
        auto it = g_live.find(m.id);
        if (it == g_live.end() || it->second.size() != m.objs.size()) continue;
        for (size_t i = 0; i < m.objs.size(); ++i) {
            const Obj& o = m.objs[i];
            if (o.an.empty() || !it->second[i].h) continue;
            std::string full = "Bearite/" + m.name + "/" + (o.name.empty() ? std::to_string(i + 1) : o.name);
            apply_live(it->second[i], o, m, full);
        }
    }
}

// -------------------------------------------------------------- отдельный мир

struct World {
    bool active = false;
    std::string id;
    uintptr_t player = 0;       // handle на Transform игрока
    int protect[3] = {0, 0, 0}; // instance id игрока, его родителя и корня: их потомков не прячем
    float saved[3] = {0, 0, 0};
    std::vector<uintptr_t> hr, hc;  // спрятанные рендереры и коллайдеры
    std::unordered_set<int> hidden;
    std::unordered_set<int> kept;  // уже проверенные и оставленные (игрок, свои объекты, мелочь рядом): повторно не разбираем
    bool camSaved = false;
    int camFlags = 1;
    float camBg[4] = {0, 0, 0, 1};
    long long lastScan = 0, lastTry = 0;
    int tries = 0;
    float here[3] = {0, 0, 0};  // где игрок сейчас: рядом с ним ничего не прячем (его модель может быть не в иерархии игрока)
    int nearKept = 0;
    long long enteredAt = 0, lastCheck = 0;  // игра при загрузке уровня может вернуть игрока на свою стартовую точку: первые секунды следим
    float sp[3] = {0, 0, 0};
    int fixes = 0;
} W;
bool g_hasPending = false;  // круг телепорта задал точку входа в мир
bool g_noReturnLoad = false;  // арена мини-игры: при выходе не возвращаемся загрузкой сцены
bool g_inPlace = false;     // мир (арена мини-игры) строится в текущей сцене без перехода в level_1: в комнате все остаются в одной сцене
V3 g_pending{0, 0, 0};

std::unordered_set<int> g_ownIds;

void* find_objects(void* type) {
    if (!type) return nullptr;
    if (F.find_objs) { void* a[1] = {type}; return inv(F.find_objs, nullptr, a); }
    if (F.find_objs_sorted) { int mode = 0; void* a[2] = {type, &mode}; return inv(F.find_objs_sorted, nullptr, a); }
    return nullptr;
}

bool is_protected(void* tr) {
    for (int i = 0; i < 10 && tr; ++i) {
        int id = inst_id(tr);
        for (int k = 0; k < 3; ++k) if (W.protect[k] && id == W.protect[k]) return true;
        tr = F.get_parent ? inv(F.get_parent, tr) : nullptr;
    }
    return false;
}

int g_uiKept = 0;
std::string name_of(void* o);
void* goClass_();
void* type_of(const char* ns, const char* name);

/** Элемент интерфейса (значок монеты в углу и т.п.): слой UI или под объектом с «canvas/hud» в имени. Такое не прячем. */
bool is_ui(void* rend, void* tr) {
    void* go = F.get_gameobject ? inv(F.get_gameobject, rend) : nullptr;
    if (go && F.get_layer) {
        void* l = inv(F.get_layer, go);
        if (l && *(const int*)obj_unbox(l) == 5) return true;
    }
    void* t = tr;
    for (int k = 0; k < 8 && t; ++k) {
        std::string n = name_of(t);
        for (auto& c : n) c = (char)tolower((unsigned char)c);
        if (n.find("canvas") != std::string::npos || n.find("hud") != std::string::npos || n.find("overlay") != std::string::npos) return true;
        t = F.get_parent ? inv(F.get_parent, t) : nullptr;
    }
    return false;
}

/** Выключает все рендереры и коллайдеры сцены, кроме игрока и объектов Bearite. Возвращает, сколько выключено. */
int hide_world() {
    g_ownIds.clear();
    W.nearKept = 0;
    g_uiKept = 0;
    if (W.active && W.player) {  // повторный обход: берём текущее место игрока
        void* ptr = target(W.player);
        void* pos = ptr ? inv(F.get_position, ptr) : nullptr;
        if (pos) memcpy(W.here, obj_unbox(pos), sizeof W.here);
    }
    for (auto& kv : g_live) for (auto& L : kv.second) {
        if (L.tid) g_ownIds.insert(L.tid);
        if (L.natClone && L.nat) if (void* ct = target(L.nat)) g_ownIds.insert(inst_id(ct));
    }
    if (void* npcT = type_of("", "NetworkPlayerController")) {  // другие игроки комнаты остаются видимыми
        if (void* na = find_objects(npcT)) {
            uintptr_t nn = arr_len(na);
            for (uintptr_t i = 0; i < nn && i < 64; ++i) {
                void* c = *(void**)arr_elem(na, sizeof(void*), i);
                void* tr = c ? inv(F.get_transform, c) : nullptr;
                void* root = tr && F.get_root ? inv(F.get_root, tr) : tr;
                if (root) g_ownIds.insert(inst_id(root));
            }
        }
    }
    int n = 0;
    for (int pass = 0; pass < 2; ++pass) {
        void* arr = find_objects(pass == 0 ? F.type_renderer : F.type_collider);
        if (!arr) continue;
        void* getEn = pass == 0 ? F.rend_get_enabled : F.col_get_enabled;
        void* setEn = pass == 0 ? F.rend_set_enabled : F.collider_enabled;
        if (!getEn || !setEn) continue;
        uintptr_t cnt = arr_len(arr);
        if (cnt > 200000) cnt = 200000;
        for (uintptr_t i = 0; i < cnt; ++i) {
            void* o = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!o) continue;
            int id = inst_id(o);
            if (id && (W.hidden.count(id) || W.kept.count(id))) continue;
            void* tr = inv(F.get_transform, o);
            if (!tr) continue;
            {
                bool own = false;
                void* t = tr;
                for (int k = 0; k < 12 && t && !own; ++k) {
                    own = g_ownIds.count(inst_id(t)) != 0;
                    if (!own) t = F.get_parent ? inv(F.get_parent, t) : nullptr;
                }
                if (own) { if (id) W.kept.insert(id); continue; }
            }
            if (is_protected(tr)) { if (id) W.kept.insert(id); continue; }
            if (pass == 0 && is_ui(o, tr)) { if (id) W.kept.insert(id); ++g_uiKept; continue; }
            if (pass == 0 && F.rend_bounds) {  // небольшие рендереры рядом с игроком (его модель) оставляем
                void* bb = inv(F.rend_bounds, o);
                if (bb) {
                    const float* f = (const float*)obj_unbox(bb);  // центр xyz, размеры xyz (половина)
                    float dx = f[0] - W.here[0], dy = f[1] - W.here[1], dz = f[2] - W.here[2];
                    if (dx * dx + dy * dy + dz * dz < 12.f && f[3] < 3.f && f[4] < 3.f && f[5] < 3.f) { ++W.nearKept; if (id) W.kept.insert(id); continue; }
                }
            }
            void* en = inv(getEn, o);
            if (!en || !*(const uint8_t*)obj_unbox(en)) continue;
            uint8_t off = 0;
            void* a[1] = {&off};
            bool ok = false;
            inv(setEn, o, a, &ok);
            if (!ok) continue;
            (pass == 0 ? W.hr : W.hc).push_back(gch_new(o, 0));
            if (id) W.hidden.insert(id);
            ++n;
        }
    }
    return n;
}

void show_world() {
    for (int pass = 0; pass < 2; ++pass) {
        auto& v = pass == 0 ? W.hr : W.hc;
        void* setEn = pass == 0 ? F.rend_set_enabled : F.collider_enabled;
        for (uintptr_t h : v) {
            void* o = target(h);
            if (o && setEn) { uint8_t on = 1; void* a[1] = {&on}; inv(setEn, o, a); }
            gch_free(h);
        }
        v.clear();
    }
    W.hidden.clear();
    W.kept.clear();
}

std::string name_of(void* o) {
    void* nm = o && F.get_name ? inv(F.get_name, o) : nullptr;
    return nm ? utf8(nm) : std::string("?");
}

// ---- поиск игрока: кандидатов несколько (тег, CharacterController, объекты «…player…»), настоящий тот, что двигается
bool g_debug = false;  // есть файл maps/_debug: тяжёлая диагностика (списки объектов, кандидаты) включена
long long g_candBuild = 0;
struct Cand { uintptr_t h = 0; int id = 0; float last[3] = {0, 0, 0}; float path = 0; std::string name, how; };
std::vector<Cand> g_cands;
long long g_candPoll = 0, g_candLog = 0;
void* g_typeTransform = nullptr;

bool bad_name(std::string n) {
    for (auto& c : n) c = (char)tolower((unsigned char)c);
    static const char* bad[] = {"photo", "camera", "audio", "music", "bearite/", "replay", "canvas", "hud", "ui ", "(ui", "menu", "shadow", "spawn", "marker", "icon", "label", "text"};
    for (const char* b : bad) if (n.find(b) != std::string::npos) return true;
    return false;
}

void cand_add(void* tr, const char* how) {
    if (!tr) return;
    int id = inst_id(tr);
    for (auto& c : g_cands) if (c.id == id) return;
    std::string nm = name_of(tr);
    if (bad_name(nm)) return;
    void* pv = inv(F.get_position, tr);
    if (!pv) return;
    Cand c;
    c.h = gch_new(tr, 0);
    c.id = id;
    memcpy(c.last, obj_unbox(pv), sizeof c.last);
    c.name = nm;
    c.how = how;
    g_cands.push_back(c);
}

void cands_rebuild() {
    std::vector<Cand> old;
    old.swap(g_cands);
    bool oc = g_crumbs;
    g_crumbs = false;
    if (F.type_kcm) if (void* arr = find_objects(F.type_kcm)) {
        uintptr_t n = arr_len(arr);
        for (uintptr_t i = 0; i < n && i < 50; ++i) {
            void* m = *(void**)arr_elem(arr, sizeof(void*), i);
            cand_add(m ? inv(F.get_transform, m) : nullptr, "KCC");
        }
    }
    if (F.find_tag && F.go_transform) {
        void* a[1] = {bearite_il2.string_new("Player")};
        void* go = inv(F.find_tag, nullptr, a);
        cand_add(go ? inv(F.go_transform, go) : nullptr, "тег Player");
    }
    if (void* arr = find_objects(F.type_cc)) {
        uintptr_t n = arr_len(arr);
        for (uintptr_t i = 0; i < n && i < 200; ++i) {
            void* cc = *(void**)arr_elem(arr, sizeof(void*), i);
            cand_add(cc ? inv(F.get_transform, cc) : nullptr, "CharacterController");
        }
    }
    bool haveKcc = false;
    for (auto& c : g_cands) if (c.how == "KCC") haveKcc = true;
    if (g_typeTransform && (g_debug || !haveKcc)) if (void* arr = find_objects(g_typeTransform)) {  // перебор всех объектов дорогой: только если мотора нет
        uintptr_t n = arr_len(arr);
        if (n > 100000) n = 100000;
        int added = 0;
        for (uintptr_t i = 0; i < n && added < 24; ++i) {
            void* tr = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!tr) continue;
            std::string nm = name_of(tr);
            std::string l = nm;
            for (auto& c : l) c = (char)tolower((unsigned char)c);
            if (l.find("player") == std::string::npos && l.find("bear") == std::string::npos && l.find("character") == std::string::npos) continue;
            size_t before = g_cands.size();
            cand_add(tr, "имя");
            if (g_cands.size() > before) ++added;
        }
    }
    g_crumbs = oc;
    for (auto& c : g_cands) for (auto& o : old) if (o.id == c.id) c.path = o.path;  // накопленный путь не теряем
    for (auto& o : old) gch_free(o.h);
}

/** Раз в секунду обновляет пути кандидатов; возвращает того, кто реально двигался (иначе первого). */
void* pick_player(long long now, bool force = false) {
    if (force || g_cands.empty() || now - g_candBuild > ((g_debug || g_cands.empty()) ? 5000 : 20000)) { g_candBuild = now; cands_rebuild(); }
    Cand* best = nullptr;
    float bestScore = 0;
    for (auto& c : g_cands) {
        void* tr = target(c.h);
        void* pv = tr ? inv(F.get_position, tr) : nullptr;
        if (!pv) { c.path = -1; continue; }
        float f[3];
        memcpy(f, obj_unbox(pv), sizeof f);
        float d = sqrtf((f[0] - c.last[0]) * (f[0] - c.last[0]) + (f[1] - c.last[1]) * (f[1] - c.last[1]) + (f[2] - c.last[2]) * (f[2] - c.last[2]));
        if (c.path >= 0 && d < 40.f) c.path += d;
        memcpy(c.last, f, sizeof f);
        float score = c.path + (c.how == "KCC" ? 100000.f : 0.f);  // мотор KCC — это сам игрок; остальные только если мотора нет
        if (c.path >= 0 && (!best || score > bestScore + 0.5f)) { best = &c; bestScore = score; }
    }
    if (g_debug && now - g_candLog > 15000 && !g_cands.empty()) {
        g_candLog = now;
        logf_("кандидаты в игроки: %d", (int)g_cands.size());
        for (size_t i = 0; i < g_cands.size() && i < 12; ++i)
            logf_("  «%s» (%s) поз %.1f %.1f %.1f, пройдено %.1f%s", g_cands[i].name.c_str(), g_cands[i].how.c_str(), g_cands[i].last[0], g_cands[i].last[1],
                  g_cands[i].last[2], g_cands[i].path, &g_cands[i] == best ? "  ← выбран" : "");
    }
    return best ? target(best->h) : nullptr;
}

void* find_player(const char** how = nullptr) {
    long long now = 0;
    { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); now = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
    void* tr = pick_player(now, true);
    if (tr) { if (how) *how = "по движению"; return tr; }
    if (!g_cands.empty()) { if (how) *how = "первый кандидат"; return target(g_cands[0].h); }
    return nullptr;
}

void teleport(void* tr, V3 pos) {
    void* go = F.get_gameobject ? inv(F.get_gameobject, tr) : nullptr;
    if (go && F.type_kcm && F.kcm_set_pos && F.get_component) {  // KCC каждый тик возвращает объект на свою позицию — двигаем через мотор
        void* b[1] = {F.type_kcm};
        void* motor = inv(F.get_component, go, b);
        if (motor) {
            uint8_t bypass = 1;
            void* a[2] = {&pos, &bypass};
            bool ok = false;
            inv(F.kcm_set_pos, motor, a, &ok);
            if (ok) return;
        }
    }
    void* cc = nullptr;
    if (go && F.type_cc && F.get_component) { void* b[1] = {F.type_cc}; cc = inv(F.get_component, go, b); }
    uint8_t off = 0, on = 1;
    if (cc && F.collider_enabled) { void* a[1] = {&off}; inv(F.collider_enabled, cc, a); }  // CharacterController иначе возвращает себя на место
    void* a[1] = {&pos};
    inv(F.set_position, tr, a);
    if (cc && F.collider_enabled) { void* c[1] = {&on}; inv(F.collider_enabled, cc, c); }
}

void set_sky(unsigned rgb) {
    if (!F.cam_main || !F.cam_set_flags || !F.cam_set_bg) return;
    void* cam = inv(F.cam_main, nullptr);
    if (!cam) return;
    if (!W.camSaved) {
        if (F.cam_get_flags) { void* r = inv(F.cam_get_flags, cam); if (r) W.camFlags = *(const int*)obj_unbox(r); }
        if (F.cam_get_bg) { void* r = inv(F.cam_get_bg, cam); if (r) memcpy(W.camBg, obj_unbox(r), sizeof W.camBg); }
        W.camSaved = true;
    }
    int fl = 2;  // CameraClearFlags.SolidColor
    void* a[1] = {&fl};
    inv(F.cam_set_flags, cam, a);
    Col c{((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, 1.f};
    void* b[1] = {&c};
    inv(F.cam_set_bg, cam, b);
}

void restore_sky() {
    if (!W.camSaved) return;
    W.camSaved = false;
    if (!F.cam_main || !F.cam_set_flags || !F.cam_set_bg) return;
    void* cam = inv(F.cam_main, nullptr);
    if (!cam) return;
    void* a[1] = {&W.camFlags};
    inv(F.cam_set_flags, cam, a);
    Col c{W.camBg[0], W.camBg[1], W.camBg[2], W.camBg[3]};
    void* b[1] = {&c};
    inv(F.cam_set_bg, cam, b);
}

bool world_enter(const MapSpec& m) {
    void* tr = find_player();
    if (!tr) {
        if (W.tries++ == 0) logf_("мир «%s»: игрок не найден (нет тега Player и CharacterController), жду", m.name.c_str());
        return false;
    }
    if (!F.type_renderer || !F.type_collider || !F.get_transform || !F.get_iid || (!F.find_objs && !F.find_objs_sorted)) {
        g_status = "error";
        g_msg = "отдельный мир недоступен: в игре вырезаны методы поиска объектов";
        logf_("%s", g_msg.c_str());
        W.lastTry = 1LL << 60;  // больше не пробуем
        return false;
    }
    g_ctx = m.id + " мир: вход";
    W.player = gch_new(tr, 0);
    W.protect[0] = inst_id(tr);
    // защищаем игрока, его родителя и корень; слишком «толстый» контейнер (весь уровень) не трогаем
    auto few = [](void* t) { void* c = F.get_child_count ? inv(F.get_child_count, t) : nullptr; return c && *(const int*)obj_unbox(c) <= 40; };
    void* par = F.get_parent ? inv(F.get_parent, tr) : nullptr;
    W.protect[1] = par && few(par) ? inst_id(par) : 0;
    void* root = tr;
    for (int i = 0; i < 12 && F.get_parent; ++i) { void* p2 = inv(F.get_parent, root); if (!p2) break; root = p2; }
    W.protect[2] = root != tr && few(root) ? inst_id(root) : 0;
    if (void* pos = inv(F.get_position, tr)) memcpy(W.saved, obj_unbox(pos), sizeof W.saved);
    memcpy(W.here, W.saved, sizeof W.here);
    {
        void* nm = F.get_name ? inv(F.get_name, tr) : nullptr;
        logf_("мир «%s»: игрок найден: «%s» (защита: сам=%d родитель=%d корень=%d)", m.name.c_str(), nm ? utf8(nm).c_str() : "?",
              W.protect[0] != 0, W.protect[1] != 0, W.protect[2] != 0);
    }

    g_crumbs = false;
    int n = hide_world();
    g_crumbs = true;
    set_sky(m.sky);
    V3 sp{m.off[0] + m.scale * m.spawn[0], m.off[1] + m.scale * m.spawn[1], m.off[2] + m.scale * m.spawn[2]};
    if (g_hasPending) { sp = g_pending; g_hasPending = false; }
    teleport(tr, sp);
    memcpy(W.here, &sp, sizeof W.here);
    W.active = true;
    W.id = m.id;
    W.tries = 0;
    W.lastScan = now_ms_fwd();
    W.enteredAt = W.lastScan;
    W.lastCheck = 0;
    W.fixes = 0;
    memcpy(W.sp, &sp, sizeof W.sp);
    logf_("мир «%s»: вход, скрыто объектов %d (рядом с игроком оставлено %d, интерфейса %d), игрок в (%.1f %.1f %.1f)", m.name.c_str(), n, W.nearKept, g_uiKept, sp.x, sp.y, sp.z);
    return true;
}

/** Выход из мира. restore=false: сцена сменилась, объекты уже уничтожены, трогать их нельзя. */
void world_exit(bool restore) {
    if (!W.active && W.hr.empty() && W.hc.empty()) return;
    g_ctx = "мир: выход";
    if (restore) {
        g_crumbs = false;
        show_world();
        g_crumbs = true;
        restore_sky();
        void* tr = target(W.player);
        if (tr) teleport(tr, V3{W.saved[0], W.saved[1], W.saved[2]});
        logf_("мир: выход, всё возвращено на место");
    } else {
        for (uintptr_t h : W.hr) gch_free(h);
        for (uintptr_t h : W.hc) gch_free(h);
        W.hr.clear(); W.hc.clear(); W.hidden.clear(); W.kept.clear();
        W.camSaved = false;
    }
    if (W.player) { gch_free(W.player); W.player = 0; }
    W.active = false;
    W.id.clear();
}

bool load_scene(const std::string& name) {
    if (!F.load_scene) return false;
    bool ok = false;
    if (F.load_arity == 2) {
        int mode = 0;  // LoadSceneMode.Single
        void* a[2] = {bearite_il2.string_new(name.c_str()), &mode};
        inv(F.load_scene, nullptr, a, &ok);
    } else {
        void* a[1] = {bearite_il2.string_new(name.c_str())};
        inv(F.load_scene, nullptr, a, &ok);
    }
    logf_("загрузка сцены «%s»: %s", name.c_str(), ok ? "запрошена" : "не удалась");
    return ok;
}

void world_update(long long now) {
    const MapSpec* want = nullptr;
    for (const auto& m : g_specs) if (m.world && m.id == g_worldWant && g_engineOk) { want = &m; break; }
    if (W.active && (!want || want->id != W.id)) {
        world_exit(true);
        if (!want && g_scene == HOST_SCENE && !g_noReturnLoad && now - g_lastLoad > 5000) {  // вышли из мира: возвращаемся туда, откуда пришли
            g_lastLoad = now;
            load_scene(g_returnScene.empty() ? "hub" : g_returnScene);
            g_returnScene.clear();
        }
    }
    if (!want) return;
    if (!W.active) {
        if ((want->scene.empty() || want->scene == HOST_SCENE) && g_scene != HOST_SCENE && !g_inPlace) {
            // мир без привязки живёт только в сцене level_1: свежая сцена без скриптов хаба, без мерцания и лагов
            if (!F.load_scene) goto enter_here;  // загрузка сцен недоступна: мир строится прямо в текущей сцене
            if (!g_wantRedirect || (g_scene != "hub" && g_scene != "backrooms")) return;
            if (now - g_lastLoad < 8000) return;
            g_lastLoad = now;
            g_wantRedirect = false;
            g_returnScene = g_scene;
            g_pendingWorld = want->id;
            logf_("мир «%s»: перехожу в сцену «%s» (вернусь в «%s»)", want->name.c_str(), HOST_SCENE, g_returnScene.c_str());
            load_scene(HOST_SCENE);
            return;
        }
        enter_here:
        if (now - W.lastTry < 1000) return;
        W.lastTry = now;
        // карта должна быть уже построена, иначе игрок упадёт в пустоту
        auto it = g_live.find(want->id);
        if (it == g_live.end() || it->second.empty()) return;
        world_enter(*want);
    } else {
      if (now - W.enteredAt < 12000 && now - W.lastCheck > 400 && W.fixes < 8 && W.player) {
        W.lastCheck = now;
        void* ptr = target(W.player);
        void* pv = ptr ? inv(F.get_position, ptr) : nullptr;
        if (pv) {
            float pp[3];
            memcpy(pp, obj_unbox(pv), sizeof pp);
            float dx = pp[0] - W.sp[0], dy = pp[1] - W.sp[1], dz = pp[2] - W.sp[2];
            if (dx * dx + dy * dy + dz * dz > 25.f * 25.f) {  // игру вернула на старт уровня или игрок упал: ставим обратно
                ++W.fixes;
                teleport(ptr, V3{W.sp[0], W.sp[1], W.sp[2]});
                logf_("мир: игрок оказался в (%.1f %.1f %.1f), возвращаю на точку появления (%d)", pp[0], pp[1], pp[2], W.fixes);
            }
        }
      }
      if (now - W.lastScan > 3000) {
        W.lastScan = now;
        g_crumbs = false;
        hide_world();  // то, что игра успела создать после входа (враги, эффекты)
        g_crumbs = true;
      }
    }
}

// ------------------------------------------------------------ круги телепорта

uintptr_t g_player = 0;       // handle на Transform игрока (для кругов)
bool g_portalLatched = true;  // игрок стоит в круге после телепорта: сработает снова, только когда выйдет и зайдёт
long long g_portalCool = 0, g_lastFind = 0;

void drop_player() {
    if (g_player) { gch_free(g_player); g_player = 0; }
    g_candBuild = 0;  // кандидатов пересоберём заново: в новой сцене старые объекты уничтожены
    g_portalLatched = true;
}

const MapSpec* find_spec(const std::string& id) {
    for (const auto& m : g_specs) if (m.id == id) return &m;
    return nullptr;
}

/** Что игра держит рядом с игроком (до 8 м): помогает найти родной круг телепорта. */
void scan_near(const float* pp, int pid) {
    if (!F.type_renderer || !F.rend_bounds || !F.get_transform) return;
    void* arr = find_objects(F.type_renderer);
    if (!arr) return;
    struct Hit { float d; std::string desc; };
    std::vector<Hit> hits;
    uintptr_t cnt = arr_len(arr);
    if (cnt > 200000) cnt = 200000;
    bool oc = g_crumbs;
    g_crumbs = false;
    for (uintptr_t i = 0; i < cnt; ++i) {
        void* o = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!o) continue;
        void* bb = inv(F.rend_bounds, o);
        if (!bb) continue;
        const float* f = (const float*)obj_unbox(bb);
        float dx = f[0] - pp[0], dy = f[1] - pp[1], dz = f[2] - pp[2];
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > 8.f || f[3] > 15.f || f[5] > 15.f) continue;
        void* tr = inv(F.get_transform, o);
        if (!tr) continue;
        bool mine = false;  // части самого игрока (тело, тень, следы) не показываем: они забивают список
        {
            void* t = tr;
            for (int k = 0; k < 14 && t && !mine; ++k) {
                if (pid && inst_id(t) == pid) mine = true;
                t = F.get_parent ? inv(F.get_parent, t) : nullptr;
            }
        }
        if (mine) continue;
        std::string nm0 = name_of(tr);
        if (nm0 == "Shadow" || nm0.rfind("Footstep", 0) == 0 || nm0.rfind("Jump VFX", 0) == 0 || nm0.rfind("Bearite/", 0) == 0) continue;
        void* par = F.get_parent ? inv(F.get_parent, tr) : nullptr;
        char buf[320];
        snprintf(buf, sizeof buf, "«%s» (родитель «%s») центр %.1f %.1f %.1f размер %.1f×%.1f×%.1f",
                 name_of(tr).c_str(), par ? name_of(par).c_str() : "-", f[0], f[1], f[2], f[3] * 2, f[4] * 2, f[5] * 2);
        hits.push_back({d, buf});
    }
    g_crumbs = oc;
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.d < b.d; });
    logf_("рядом с игроком (до 8 м): %d рендереров, ближайшие:", (int)hits.size());
    for (size_t i = 0; i < hits.size() && i < 25; ++i) logf_("  %.1f м: %s", hits[i].d, hits[i].desc.c_str());
}

void* goClass_() { static void* k = bearite_find_class("UnityEngine", "GameObject"); return k; }

void* find_native(const std::string& name) {
    if (!g_typeTransform || !F.get_transform) return nullptr;
    void* arr = find_objects(g_typeTransform);
    if (!arr) return nullptr;
    bool oc = g_crumbs;
    g_crumbs = false;
    void* found = nullptr;
    uintptr_t n = arr_len(arr);
    if (n > 100000) n = 100000;
    for (uintptr_t i = 0; i < n && !found; ++i) {
        void* tr = *(void**)arr_elem(arr, sizeof(void*), i);
        if (tr && name_of(tr) == name) found = tr;
    }
    if (!found && F.find_all) {   // в сцене нет — ищем среди выключенных объектов и заготовок, загруженных в память
        void* a[1] = {g_typeTransform};
        if (void* all = inv(F.find_all, nullptr, a)) {
            uintptr_t m = arr_len(all);
            if (m > 200000) m = 200000;
            for (uintptr_t i = 0; i < m && !found; ++i) {
                void* tr = *(void**)arr_elem(all, sizeof(void*), i);
                if (tr && name_of(tr) == name) found = tr;
            }
        }
    }
    g_crumbs = oc;
    return found;
}

/** Выключает скрипты и триггеры внутри объекта (платформа перестаёт запускать уровень). */
void disable_scripts(Live& L, void* go, const std::string& what) {
    int nb = 0, nt = 0;
    std::string names;
    if (go && F.get_comps_children) {
        for (int pass = 0; pass < 2; ++pass) {
            void* type = pass == 0 ? F.type_mono : F.type_collider;
            void* getEn = pass == 0 ? F.beh_get_enabled : F.col_get_enabled;
            void* setEn = pass == 0 ? F.beh_set_enabled : F.collider_enabled;
            if (!type || !getEn || !setEn) continue;
            uint8_t inc = 1;
            void* a[2] = {type, &inc};
            void* comps = inv(F.get_comps_children, go, a);
            if (!comps) continue;
            uintptr_t cn = arr_len(comps);
            for (uintptr_t i = 0; i < cn && i < 200; ++i) {
                void* c = *(void**)arr_elem(comps, sizeof(void*), i);
                if (!c) continue;
                if (pass == 1) {  // у коллайдеров гасим только триггеры: твёрдую платформу оставляем
                    void* it = F.col_is_trigger ? inv(F.col_is_trigger, c) : nullptr;
                    if (!it || !*(const uint8_t*)obj_unbox(it)) continue;
                }
                void* en = inv(getEn, c);
                if (!en || !*(const uint8_t*)obj_unbox(en)) continue;
                uint8_t off = 0;
                void* b[1] = {&off};
                bool ok = false;
                inv(setEn, c, b, &ok);
                if (!ok) continue;
                L.natOff.push_back({gch_new(c, 0), pass});
                if (pass == 0) { ++nb; void* k = obj_class ? obj_class(c) : nullptr; if (k && names.size() < 200) names += std::string(names.empty() ? "" : ", ") + class_name(k); }
                else ++nt;
            }
        }
    }
    logf_("%s: выключено скриптов %d, триггеров %d%s%s", what.c_str(), nb, nt, names.empty() ? "" : " — ", names.c_str());
}

/** Ищет родной объект по имени и занимает его: выключает то, что запускает уровень. */
bool bind_native(Live& L, const std::string& name) {
    void* found = find_native(name);
    if (!found) return false;
    L.nat = gch_new(found, 0);
    void* go = F.get_gameobject ? inv(F.get_gameobject, found) : nullptr;
    disable_scripts(L, go, "родной круг «" + name + "» найден и занят");
    set_disc(L, false);
    return true;
}

/** Делает копию родного объекта (платформа запуска уровня) на месте круга; оригинал не трогает.
 *  Копия создаётся под выключенным родителем: пока он выключен, Awake/OnEnable не вызываются, поэтому PhotonView и прочие скрипты
 *  не успевают зарегистрироваться (иначе «Duplicate key» у Photon). Скрипты удаляются до включения. */
bool clone_native(Live& L, const std::string& name, const V3& pos, float k, const std::string& worldId = "") {
    void* tmpl = find_native(name);
    if (!tmpl || !F.go_transform) return false;
    void* tgo = F.get_gameobject ? inv(F.get_gameobject, tmpl) : nullptr;
    if (!tgo) return false;
    void* holder = nullptr;
    void* cgo = nullptr;
    bool safe = F.instantiate_parent && F.go_ctor_str && F.set_active && F.set_parent && F.destroy_imm && F.get_comps_children && F.type_mono && goClass_();
    if (safe) {
        holder = obj_new(goClass_());
        bool ok = false;
        void* na[1] = {bearite_il2.string_new("Bearite/holder")};
        inv(F.go_ctor_str, holder, na, &ok);
        if (ok) {
            uint8_t off = 0;
            void* sa[1] = {&off};
            inv(F.set_active, holder, sa);
            void* htr = inv(F.go_transform, holder);
            void* ia[2] = {tgo, htr};
            cgo = inv(F.instantiate_parent, nullptr, ia);
        }
        if (!cgo) { safe = false; holder = nullptr; }
    }
    if (!cgo) {  // запасной путь: прямая копия (скрипты выключаем после; Photon может ругнуться)
        if (!F.instantiate) return false;
        void* a[1] = {tgo};
        cgo = inv(F.instantiate, nullptr, a);
        if (!cgo) return false;
    }
    void* ctr = inv(F.go_transform, cgo);
    if (!ctr) return false;
    L.nat = gch_new(ctr, 0);
    L.natClone = true;
    // то, что мир спрятал у оригинала, в копии должно быть включено
    if (F.get_comps_children) for (int pass = 0; pass < 2; ++pass) {
        void* type = pass == 0 ? F.type_renderer : F.type_collider;
        void* setEn = pass == 0 ? F.rend_set_enabled : F.collider_enabled;
        if (!type || !setEn) continue;
        uint8_t inc = 1;
        void* b1[2] = {type, &inc};
        void* b2[2] = {type, &inc};
        void* tc = inv(F.get_comps_children, tgo, b1);
        void* cc = inv(F.get_comps_children, cgo, b2);
        if (!tc || !cc) continue;
        uintptr_t n = arr_len(tc);
        if (arr_len(cc) < n) n = arr_len(cc);
        for (uintptr_t i = 0; i < n && i < 400; ++i) {
            void* t1 = *(void**)arr_elem(tc, sizeof(void*), i);
            void* c1 = *(void**)arr_elem(cc, sizeof(void*), i);
            if (t1 && c1 && W.hidden.count(inst_id(t1))) { uint8_t on = 1; void* e[1] = {&on}; inv(setEn, c1, e); }
        }
    }
    bool full = false;
    if (safe && !worldId.empty()) {
        // копия остаётся настоящей платформой: свой PhotonView-id, чтобы не было «Duplicate key», остальное родное
        void* pvT = type_of("Photon.Pun", "PhotonView");
        void* pvK = bearite_find_class("Photon.Pun", "PhotonView");
        void* setId = pvK ? bearite_il2.class_get_method_from_name(pvK, "set_ViewID", 1) : nullptr;
        if (pvT && setId && F.get_comps_children) {
            uint8_t inc = 1;
            void* a[2] = {pvT, &inc};
            void* arr = inv(F.get_comps_children, cgo, a);
            static int nextId = 960;
            int cnt = 0;
            if (arr) for (uintptr_t i = 0; i < arr_len(arr) && i < 8; ++i) {
                void* pv = *(void**)arr_elem(arr, sizeof(void*), i);
                if (!pv) continue;
                int nid = nextId--;
                void* ia[1] = {&nid};
                bool ok = false;
                inv(setId, pv, ia, &ok);
                if (ok) ++cnt;
            }
            full = cnt > 0;
            logf_("копия платформы: PhotonView переназначено %d", cnt);
        } else {
            logf_("копия платформы: нет PhotonView.set_ViewID (type=%d set=%d), делаю без скриптов", pvT != nullptr, setId != nullptr);
        }
    }
    if (full) {
        void* pa[1] = {nullptr};
        inv(F.set_parent, ctr, pa);
        if (holder) { void* da[1] = {holder}; inv(F.destroy, nullptr, da); }
        L.nativeFull = true;
        g_cloneWorld[inst_id(ctr)] = worldId;
        logf_("копия платформы «%s» создана с родными скриптами (мир «%s»)", name.c_str(), worldId.c_str());
    } else if (safe) {
        // скрипты и триггеры удаляем целиком, пока копия выключена
        int nb = 0, nt = 0;
        std::string names;
        for (int pass = 0; pass < 2; ++pass) {
            void* type = pass == 0 ? F.type_mono : F.type_collider;
            uint8_t inc = 1;
            void* a[2] = {type, &inc};
            void* comps = inv(F.get_comps_children, cgo, a);
            if (!comps) continue;
            uintptr_t cn = arr_len(comps);
            for (uintptr_t i = 0; i < cn && i < 200; ++i) {
                void* c = *(void**)arr_elem(comps, sizeof(void*), i);
                if (!c) continue;
                if (pass == 1) {
                    void* it = F.col_is_trigger ? inv(F.col_is_trigger, c) : nullptr;
                    if (!it || !*(const uint8_t*)obj_unbox(it)) continue;
                }
                if (pass == 0) { void* kl = obj_class ? obj_class(c) : nullptr; if (kl && names.size() < 200) names += std::string(names.empty() ? "" : ", ") + class_name(kl); }
                void* da[1] = {c};
                bool ok = false;
                inv(F.destroy_imm, nullptr, da, &ok);
                if (ok) (pass == 0 ? nb : nt)++;
            }
        }
        void* pa[1] = {nullptr};
        inv(F.set_parent, ctr, pa);  // отцепляем от выключенного родителя: копия становится активной уже без скриптов
        if (holder) { void* da[1] = {holder}; inv(F.destroy, nullptr, da); }
        logf_("копия платформы «%s» создана без скриптов: удалено скриптов %d, триггеров %d — %s", name.c_str(), nb, nt, names.c_str());
    } else {
        disable_scripts(L, cgo, "копия платформы «" + name + "» создана (запасной путь)");
    }
    void* sc = F.get_local_scale ? inv(F.get_local_scale, tmpl) : nullptr;
    if (sc) {
        float v[3];
        memcpy(v, obj_unbox(sc), sizeof v);
        V3 ns{v[0] * k, v[1] * k, v[2] * k};
        void* c[1] = {&ns};
        inv(F.set_scale, ctr, c);
    }
    void* pp[1] = {const_cast<V3*>(&pos)};
    inv(F.set_position, ctr, pp);
    set_disc(L, false);
    return true;
}

/** Копия модели игры по имени: только вид и коллайдеры, без скриптов (иначе она ведёт себя как оригинал и ломает сеть). */
void* make_prop(const std::string& name, float* base) {
    void* tmpl = find_native(name);
    if (!tmpl || !F.go_transform || !F.get_gameobject) return nullptr;
    void* tgo = F.get_gameobject ? inv(F.get_gameobject, tmpl) : nullptr;
    if (!tgo) return nullptr;
    if (!(F.instantiate_parent && F.go_ctor_str && F.set_active && F.set_parent && F.destroy_imm && F.get_comps_children && F.type_mono && goClass_())) return nullptr;
    void* holder = obj_new(goClass_());
    bool ok = false;
    void* na[1] = {bearite_il2.string_new("Bearite/holder")};
    inv(F.go_ctor_str, holder, na, &ok);
    if (!ok) return nullptr;
    uint8_t off = 0; void* sa[1] = {&off};
    inv(F.set_active, holder, sa);
    void* htr = inv(F.go_transform, holder);
    void* ia[2] = {tgo, htr};
    void* cgo = inv(F.instantiate_parent, nullptr, ia);
    if (!cgo) return nullptr;
    // скрипты и триггеры вон, пока копия выключена
    for (int pass = 0; pass < 2; ++pass) {
        void* type = pass == 0 ? F.type_mono : F.type_collider;
        uint8_t inc = 1;
        void* a[2] = {type, &inc};
        void* comps = inv(F.get_comps_children, cgo, a);
        if (!comps) continue;
        uintptr_t cn = arr_len(comps);
        for (uintptr_t i = 0; i < cn && i < 300; ++i) {
            void* c = *(void**)arr_elem(comps, sizeof(void*), i);
            if (!c) continue;
            if (pass == 1) { void* it = F.col_is_trigger ? inv(F.col_is_trigger, c) : nullptr; if (!it || !*(const uint8_t*)obj_unbox(it)) continue; }
            void* da[1] = {c}; bool ok2 = false;
            inv(F.destroy_imm, nullptr, da, &ok2);
        }
    }
    void* ctr = inv(F.go_transform, cgo);
    void* pa[1] = {nullptr};
    inv(F.set_parent, ctr, pa);
    { void* da[1] = {holder}; inv(F.destroy, nullptr, da); }
    // то, что игра прячет у оригинала, в копии включаем (рендереры могли быть выключены родителем)
    void* ls = F.get_lossy_scale ? inv(F.get_lossy_scale, tmpl) : (F.get_local_scale ? inv(F.get_local_scale, tmpl) : nullptr);
    if (ls) { float v[3]; memcpy(v, obj_unbox(ls), sizeof v); base[0] = v[0]; base[1] = v[1]; base[2] = v[2]; }
    logf_("модель игры «%s» создана", name.c_str());
    return cgo;
}

/** Диагностика: какие скрипты висят на камнях и прочих объектах, которые можно брать в руки (для будущей физики захвата). */
void log_grabbables() {
    if (!g_typeTransform || !F.get_gameobject || !F.get_comps_children || !F.type_mono) return;
    void* arr = find_objects(g_typeTransform);
    if (!arr) return;
    static const char* kw[] = {"rock", "stone", "boulder", "pebble", "камен", "pickup", "grab", "throw", "carry"};
    void* tRb = type_of("UnityEngine", "Rigidbody");
    bool oc = g_crumbs; g_crumbs = false;
    uintptr_t n = arr_len(arr);
    if (n > 100000) n = 100000;
    int logged = 0;
    for (uintptr_t i = 0; i < n && logged < 14; ++i) {
        void* tr = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!tr) continue;
        std::string nm = name_of(tr), low = nm;
        for (char& ch : low) ch = (char)tolower((unsigned char)ch);
        bool hit = false;
        for (const char* k : kw) if (low.find(k) != std::string::npos) { hit = true; break; }
        if (!hit) continue;
        void* go = inv(F.get_gameobject, tr);
        if (!go) continue;
        std::string cls;
        uint8_t inc = 1; void* a[2] = {F.type_mono, &inc};
        if (void* comps = inv(F.get_comps_children, go, a)) {
            uintptr_t cn = arr_len(comps);
            for (uintptr_t q = 0; q < cn && q < 12; ++q) {
                void* c = *(void**)arr_elem(comps, sizeof(void*), q);
                void* k = c ? obj_class(c) : nullptr;
                if (k) { cls += class_name(k); cls += ' '; }
            }
        }
        bool rb = false;
        if (tRb && F.get_component) { void* ra[1] = {tRb}; rb = inv(F.get_component, go, ra) != nullptr; }
        logf_("берётся в руки? «%s»: rigidbody=%d, скрипты: %s", nm.c_str(), rb, cls.c_str());
        ++logged;
    }
    g_crumbs = oc;
}

/** Один раз за сцену: ищет по имени объекты, похожие на круг/портал/вход (чтобы найти родной круг телепорта). */
void scan_names() {
    if (!g_typeTransform || !F.get_transform) return;
    void* arr = find_objects(g_typeTransform);
    if (!arr) return;
    static const char* kw[] = {"portal", "teleport", "circle", "pad", "warp", "entrance", "entry", "door", "gate", "exit", "enter", "ring", "disc", "lobby", "level select", "arcade", "travel", "zone"};
    bool oc = g_crumbs;
    g_crumbs = false;
    uintptr_t n = arr_len(arr);
    if (n > 100000) n = 100000;
    std::vector<std::string> seen;
    int shown = 0;
    logf_("поиск круга/портала по имени (объектов в сцене %d):", (int)n);
    for (uintptr_t i = 0; i < n && shown < 70; ++i) {
        void* tr = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!tr) continue;
        std::string nm = name_of(tr), l = nm;
        for (auto& c : l) c = (char)tolower((unsigned char)c);
        if (l.rfind("bearite/", 0) == 0) continue;
        bool hit = false;
        for (const char* k : kw) if (l.find(k) != std::string::npos) { hit = true; break; }
        if (!hit) continue;
        void* par = F.get_parent ? inv(F.get_parent, tr) : nullptr;
        std::string pn = par ? name_of(par) : "-";
        std::string key = nm + "|" + pn;
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
        seen.push_back(key);
        void* pv = inv(F.get_position, tr);
        const float* f = pv ? (const float*)obj_unbox(pv) : nullptr;
        logf_("  «%s» (родитель «%s») поз %.1f %.1f %.1f", nm.c_str(), pn.c_str(), f ? f[0] : 0.f, f ? f[1] : 0.f, f ? f[2] : 0.f);
        ++shown;
    }
    g_crumbs = oc;
}

/** Центр круга: свой — по координатам карты, родной — там, где сейчас стоит занятый объект игры. */
bool portal_center(const MapSpec& m, const Obj& o, Live& L, long long now, float* c) {
    if (!o.bind.empty() && o.clone) {  // копия платформы на месте круга: центр — координаты круга
        for (int k = 0; k < 3; ++k) c[k] = m.off[k] + m.scale * o.p[k];
        {   // назначение круга могли поменять после создания копии: пересоздаём в нужном виде
            const MapSpec* wt0 = o.dest.empty() || o.dest[0] == '@' ? nullptr : find_spec(o.dest);
            bool needFull = wt0 && wt0->world;
            if (L.nat && L.natClone && L.nativeFull != needFull) { release_native(L, true); L.natTry = 0; }
        }
        if (!L.nat && now - L.natTry >= 3000) {
            L.natTry = now;
            float kk = m.scale * (o.s[0] > o.s[2] ? o.s[0] : o.s[2]) / 3.0f;
            const MapSpec* wt = o.dest.empty() || o.dest[0] == '@' ? nullptr : find_spec(o.dest);
            std::string wid = wt && wt->world ? wt->id : "";
            if (!clone_native(L, o.bind, V3{c[0], c[1], c[2]}, kk < 0.05f ? 0.05f : kk, wid) && !L.natMiss) {
                L.natMiss = true;
                logf_("платформа «%s» для копии в этой сцене не найдена (повторю, когда сменится сцена)", o.bind.c_str());
            }
        }
        return true;
    }
    if (o.bind.empty()) {
        for (int k = 0; k < 3; ++k) c[k] = m.off[k] + m.scale * o.p[k];
        return true;
    }
    if (!L.nat) {
        if (now - L.natTry < 3000) return false;
        L.natTry = now;
        if (!bind_native(L, o.bind)) {
            if (!L.natMiss) { L.natMiss = true; logf_("родной круг «%s» в этой сцене не найден (повторю поиск, когда сменится сцена)", o.bind.c_str()); }
            return false;
        }
    }
    void* tr = target(L.nat);
    void* pv = tr ? inv(F.get_position, tr) : nullptr;
    if (!pv) { release_native(L, false); return false; }
    memcpy(c, obj_unbox(pv), 3 * sizeof(float));
    return true;
}

bool g_promptOpen = false;
long long g_promptT = 0;
std::string g_promptId;

/** Вход в мир после ответа «Вперёд!» в окне уровня. */
void enter_world_from_prompt(const MapSpec* t) {
    V3 sp{t->off[0] + t->scale * t->spawn[0], t->off[1] + t->scale * t->spawn[1], t->off[2] + t->scale * t->spawn[2]};
    if (W.active && W.id == t->id) {
        void* tr = g_player ? target(g_player) : nullptr;
        if (tr) teleport(tr, sp);
        return;
    }
    g_noReturnLoad = false;
    g_pending = sp;
    g_hasPending = true;
    g_wantRedirect = true;
    g_worldRt = t->id;
    refresh_world_want();
    logf_("окно уровня: вход в мир «%s»", t->name.c_str());
}

/** Окно уровня рисует лаунчер (процесс игры, GameActivity): мы кладём maps/_prompt и ждём maps/_answer. */
void prompt_poll(long long now) {
    if (!g_promptOpen) return;
    std::string ans = g_mapsDir + "/_answer";
    if (FILE* f = fopen(ans.c_str(), "r")) {
        char buf[200] = {0};
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        (void)n;
        unlink((g_mapsDir + "/_prompt").c_str());
        unlink(ans.c_str());
        g_promptOpen = false;
        if (strncmp(buf, "go", 2) == 0) {
            if (const MapSpec* t = find_spec(g_promptId)) enter_world_from_prompt(t);
        } else {
            logf_("окно уровня: отмена");
        }
    } else if (now - g_promptT > 180000) {
        unlink((g_mapsDir + "/_prompt").c_str());
        g_promptOpen = false;
        logf_("окно уровня: ответа не было, закрываю");
    }
}

void prompt_open(const MapSpec* t, long long now) {
    std::string tmp = g_mapsDir + "/_prompt.tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) { logf_("окно уровня: не удалось записать файл"); return; }
    auto clean = [](std::string s) { for (auto& c : s) if (c == '\t' || c == '\n' || c == '\r') c = ' '; return s; };
    fprintf(f, "%s\t%s\t%s\t%s\n", t->id.c_str(), clean(t->name).c_str(), clean(t->cover).c_str(), clean(t->desc).c_str());
    fclose(f);
    rename(tmp.c_str(), (g_mapsDir + "/_prompt").c_str());
    unlink((g_mapsDir + "/_answer").c_str());
    g_promptOpen = true;
    g_promptT = now;
    g_promptId = t->id;
    logf_("окно уровня «%s»: показываю", t->name.c_str());
}

// ------------------------------------------------------------------ монеты
// Шаг «coin»: собранные монеты запоминаются в maps/_coins (первая строка — сколько всего собрано, дальше ключи) и переживают перезапуск игры.
std::unordered_set<std::string> g_coinGot;
bool g_coinLoaded = false;

std::string coin_key(const MapSpec& m, const Obj& o) {
    char b[96];
    snprintf(b, sizeof b, "@%.2f,%.2f,%.2f", o.p[0], o.p[1], o.p[2]);
    return m.id + b;
}

void coin_load() {
    if (g_coinLoaded) return;
    g_coinLoaded = true;
    if (FILE* f = fopen((g_mapsDir + "/_coins").c_str(), "r")) {
        char line[256];
        bool first = true;
        while (fgets(line, sizeof line, f)) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            if (first) { first = false; continue; }
            if (!l.empty()) g_coinGot.insert(l);
        }
        fclose(f);
    }
}

/** Достижение самого Bearite: строка «bearite<TAB>id» в filesDir/_ach (лаунчер покажет «★ Достижение»). */
void bearite_ach(const char* id) {
    if (FILE* f = fopen((g_mapsDir + "/../_ach").c_str(), "a")) { fprintf(f, "bearite\t%s\n", id); fclose(f); }
}

void coin_save() {
    std::string tmp = g_mapsDir + "/.coins.tmp", fin = g_mapsDir + "/_coins";
    if (FILE* f = fopen(tmp.c_str(), "w")) {
        fprintf(f, "%d\n", (int)g_coinGot.size());
        for (const auto& k : g_coinGot) fprintf(f, "%s\n", k.c_str());
        fclose(f);
        rename(tmp.c_str(), fin.c_str());
    }
}

// ------------------------------------------------------------------ мини-игры карт
// Правила задаёт редактор (goal/timer/win/lose). Время идёт, когда игрок отошёл от точки старта; победа или поражение
// показываются через maps/_mgevent, состояние (время, монеты) — в maps/_minigame; потом игрок возвращается на старт, монеты возвращаются.
struct Mg { long long startT = 0, endT = 0; bool ended = false, win = false; };
std::map<std::string, Mg> g_mg;
long long g_mgStatusT = 0;
bool g_mgStatusOn = false;

void mg_write(const std::string& name, const std::string& text) {
    std::string path = g_mapsDir + "/" + name, tmp = g_mapsDir + "/.mg.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) { fputs(text.c_str(), f); fclose(f); rename(tmp.c_str(), path.c_str()); }
}

void mini_tick(const float* pp, void* tr, long long now) {
    bool anyMg = false;
    for (const auto& m : g_specs) {
        if (m.goal.empty() || !m.enabled) continue;
        auto it = g_live.find(m.id);
        if (it == g_live.end()) continue;
        int total = 0, got = 0; bool haveFinish = false;
        for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i) {
            if (!it->second[i].h) continue;
            if (m.objs[i].shape == "coin") { ++total; if (g_coinGot.count(coin_key(m, m.objs[i]))) ++got; }
            else if (m.objs[i].shape == "finish") haveFinish = true;
        }
        if (total == 0 && !haveFinish) continue;
        anyMg = true;
        Mg& g = g_mg[m.id];
        float sp[3] = {m.off[0] + m.scale * m.spawn[0], m.off[1] + m.scale * m.spawn[1], m.off[2] + m.scale * m.spawn[2]};
        if (g.ended) {
            if (now - g.endT < 3500) continue;
            // новый заход: монеты возвращаются, игрок на старт
            for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i)
                if (m.objs[i].shape == "coin") { g_coinGot.erase(coin_key(m, m.objs[i])); it->second[i].hidden = false; }
            coin_save();
            if (tr) teleport(tr, V3{sp[0], sp[1], sp[2]});
            g = Mg();
            continue;
        }
        float dx = pp[0] - sp[0], dz = pp[2] - sp[2];
        if (!g.startT && dx * dx + dz * dz > 2.25f * m.scale * m.scale) g.startT = now;
        bool touched = false;
        for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i) {
            const Obj& o = m.objs[i];
            if (o.shape != "finish" || !it->second[i].h) continue;
            float cx = m.off[0] + m.scale * o.p[0], cy = m.off[1] + m.scale * o.p[1], cz = m.off[2] + m.scale * o.p[2];
            float r = 0.5f * m.scale * (o.s[0] > o.s[2] ? o.s[0] : o.s[2]) + 0.4f;
            float ex = pp[0] - cx, ez = pp[2] - cz, ey = pp[1] - cy;
            if (ex * ex + ez * ez < r * r && ey > -1.5f * m.scale && ey < 3.0f * m.scale) touched = true;
        }
        bool coinsOk = total == 0 || got >= total;
        bool needCoins = m.goal == "coins" || m.goal == "both", needFin = m.goal == "finish" || m.goal == "both";
        bool win = g.startT && (!needCoins || (total > 0 && coinsOk)) && (!needFin || touched);
        double elapsed = g.startT ? (now - g.startT) / 1000.0 : 0;
        double left = m.timer > 0 ? m.timer - elapsed : -1;
        bool lose = g.startT && m.timer > 0 && left <= 0;
        if (win || lose) {
            g.ended = true; g.win = win; g.endT = now;
            std::string msg = win ? (m.winMsg.empty() ? "Победа!" : m.winMsg) : (m.loseMsg.empty() ? "Время вышло!" : m.loseMsg);
            if (win) bearite_ach("finish");
            mg_write("_mgevent", std::string(win ? "win" : "lose") + "\t" + msg + "\n");
            logf_("мини-игра «%s»: %s", m.name.c_str(), win ? "победа" : "поражение");
        }
        if (now - g_mgStatusT > 400) {
            g_mgStatusT = now; g_mgStatusOn = true;
            char b[160];
            snprintf(b, sizeof b, "1\t%d\t%d\t%d\t%d\n", m.timer > 0 ? (int)(left < 0 ? 0 : left + 0.99) : -1, got, total, g.startT ? 1 : 0);
            mg_write("_minigame", b);
        }
    }
    if (!anyMg && g_mgStatusOn) { g_mgStatusOn = false; unlink((g_mapsDir + "/_minigame").c_str()); }
}

/** Монета собирается, когда игрок подходит ближе радиуса; собранная прячется (размер 0) и больше не появляется. */
void mini_tick(const float* pp, void* tr, long long now);

void coins_tick(const float* pp, void* tr, long long now) {
    coin_load();
    for (const auto& m : g_specs) {
        auto it = g_live.find(m.id);
        if (it == g_live.end()) continue;
        for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i) {
            const Obj& o = m.objs[i];
            Live& L = it->second[i];
            if (o.shape != "coin" || !L.h) continue;
            std::string key = coin_key(m, o);
            if (g_coinGot.count(key)) { if (!L.hidden) L.hidden = true; continue; }
            float cx = m.off[0] + m.scale * o.p[0], cy = m.off[1] + m.scale * o.p[1], cz = m.off[2] + m.scale * o.p[2];
            float r = 0.5f * m.scale * (o.s[0] > o.s[2] ? o.s[0] : o.s[2]) + 0.6f;
            float dx = pp[0] - cx, dy = pp[1] + 0.8f - cy, dz = pp[2] - cz;   // центр медведя примерно на высоте пояса
            if (dx * dx + dz * dz < r * r && dy > -1.6f * m.scale && dy < 1.6f * m.scale) {
                g_coinGot.insert(key);
                L.hidden = true;
                coin_save();
                bearite_ach("first_coin");
                if (g_coinGot.size() >= 10) bearite_ach("coins_10");
                logf_("монета собрана: всего %d", (int)g_coinGot.size());
            }
        }
    }
    mini_tick(pp, tr, now);
}

// ------------------------------------------------------------------ метки для модов
// Моды ищут объекты карт по метке: bearite_tag_query(tag, -1, ...) — сколько их, index >= 0 — мировая позиция и размер объекта.
// bearite_tag_visible скрывает/показывает объект (скрытый не виден и не мешает). Вызывается из libbearite через dlsym.
extern "C" __attribute__((visibility("default")))
int bearite_tag_query(const char* tag, int index, float* pos3, float* size3) {
    if (!tag || !*tag) return 0;
    int n = 0;
    for (const auto& m : g_specs) {
        auto it = g_live.find(m.id);
        if (it == g_live.end()) continue;
        for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i) {
            const Obj& o = m.objs[i];
            if (o.tag != tag || !it->second[i].h) continue;
            if (index >= 0 && n == index) {
                if (pos3) for (int k = 0; k < 3; ++k) pos3[k] = m.off[k] + m.scale * o.p[k];
                if (size3) for (int k = 0; k < 3; ++k) size3[k] = m.scale * o.s[k];
                return 1;
            }
            ++n;
        }
    }
    return index < 0 ? n : 0;
}

extern "C" __attribute__((visibility("default")))
void bearite_tag_visible(const char* tag, int index, int visible) {
    if (!tag || !*tag) return;
    int n = 0;
    for (const auto& m : g_specs) {
        auto it = g_live.find(m.id);
        if (it == g_live.end()) continue;
        for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i) {
            if (m.objs[i].tag != tag || !it->second[i].h) continue;
            if (index < 0 || n == index) it->second[i].hidden = !visible;
            ++n;
        }
    }
}

void portals_tick(long long now) {
    bool any = false;
    for (const auto& m : g_specs) {
        auto it = g_live.find(m.id);
        if (it == g_live.end()) continue;
        for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i)
            if ((m.objs[i].shape == "portal" || m.objs[i].shape == "coin" || m.objs[i].shape == "finish") && it->second[i].h) { any = true; break; }
        if (any) break;
    }
    if (!any) return;
    static long long lastDiag = 0;
    bool diag = false;
    if (now - lastDiag > 3000) {
        lastDiag = now;
        g_debug = access((g_mapsDir + "/_debug").c_str(), F_OK) == 0;  // подробная диагностика только по файлу maps/_debug
        diag = g_debug;
    }
    void* tr = g_player ? target(g_player) : nullptr;
    if (!tr || now - g_lastFind >= 1000) {  // перепроверяем раз в секунду: выбираем того кандидата, кто двигается
        g_lastFind = now;
        void* nt = pick_player(now);
        if (!nt && !tr) {
            if (diag) logf_("круги: игрок не найден (нет кандидатов)");
            return;
        }
        if (nt && (!tr || inst_id(nt) != inst_id(tr))) {
            if (g_player) gch_free(g_player);
            g_player = gch_new(nt, 0);
            tr = nt;
            logf_("круги: игрок = «%s»", name_of(nt).c_str());
        }
    }
    void* pv = tr ? inv(F.get_position, tr) : nullptr;
    if (!pv) { if (g_player) { gch_free(g_player); g_player = 0; } return; }
    float pp[3];
    memcpy(pp, obj_unbox(pv), sizeof pp);
    coins_tick(pp, tr, now);
    if (diag) {
        static std::string scNames;
        static long long scSince = 0;
        if (scNames != g_scene) { scNames = g_scene; scSince = now; }
        if (scSince && now - scSince > 5000) { scSince = 0; scan_names(); log_grabbables(); }
    }
    if (diag) {
        static float lastScan[3] = {1e9f, 0, 0};
        static long long lastScanT = 0;
        float mx = pp[0] - lastScan[0], my = pp[1] - lastScan[1], mz = pp[2] - lastScan[2];
        if (mx * mx + my * my + mz * mz > 9.f || now - lastScanT > 12000) { lastScanT = now; memcpy(lastScan, pp, sizeof lastScan); { void* ptr = g_player ? target(g_player) : nullptr; scan_near(pp, ptr ? inst_id(ptr) : 0); } }
        float best = 1e30f, bdy = 0, br = 0; std::string bn;
        for (const auto& m : g_specs) {
            auto it = g_live.find(m.id);
            if (it == g_live.end()) continue;
            for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i) {
                const Obj& o = m.objs[i];
                if (o.shape != "portal" || !it->second[i].h) continue;
                float cc[3];
                if (!portal_center(m, o, it->second[i], now, cc)) continue;
                float dx = pp[0] - cc[0], dz = pp[2] - cc[2];
                float d = sqrtf(dx * dx + dz * dz);
                if (d < best) { best = d; bdy = pp[1] - cc[1]; br = 0.5f * m.scale * (o.s[0] > o.s[2] ? o.s[0] : o.s[2]); bn = o.name; }
            }
        }
        logf_("круги: игрок (%.1f %.1f %.1f), ближайший «%s»: расстояние %.1f, радиус %.1f, dy %.1f, защёлка %d",
              pp[0], pp[1], pp[2], bn.c_str(), best, br, bdy, (int)g_portalLatched);
    }
    const MapSpec* hit = nullptr;
    const Obj* hitObj = nullptr;
    for (const auto& m : g_specs) {
        auto it = g_live.find(m.id);
        if (it == g_live.end()) continue;
        for (size_t i = 0; i < m.objs.size() && i < it->second.size(); ++i) {
            const Obj& o = m.objs[i];
            if (o.shape != "portal" || !it->second[i].h) continue;
            float cc[3];
            if (!portal_center(m, o, it->second[i], now, cc)) continue;
            if (it->second[i].nativeFull) continue;  // такой круг обрабатывает сама игра
            float cx = cc[0], cy = cc[1], cz = cc[2];
            float r = 0.5f * m.scale * (o.s[0] > o.s[2] ? o.s[0] : o.s[2]);
            float dx = pp[0] - cx, dz = pp[2] - cz, dy = pp[1] - cy;
            if (dx * dx + dz * dz < r * r && dy > -1.0f * m.scale && dy < (2.5f + o.s[1]) * m.scale) { hit = &m; hitObj = &o; break; }
        }
        if (hit) break;
    }
    if (!hit) { g_portalLatched = false; return; }
    if (g_portalLatched || now < g_portalCool) return;
    g_portalLatched = true;
    g_portalCool = now + 1500;
    const std::string& d = hitObj->dest;
    g_ctx = hit->id + " круг телепорта";
    if (d == "@exit") {
        if (W.active) { g_worldRt = "@exit"; refresh_world_want(); logf_("круг телепорта «%s»: выход из мира", hitObj->name.c_str()); }
    } else if (d.empty()) {
        teleport(tr, V3{hit->off[0] + hit->scale * hitObj->dp[0], hit->off[1] + hit->scale * hitObj->dp[1], hit->off[2] + hit->scale * hitObj->dp[2]});
        logf_("круг телепорта «%s»: в точку этой карты", hitObj->name.c_str());
    } else if (const MapSpec* t = find_spec(d)) {
        V3 sp{t->off[0] + t->scale * t->spawn[0], t->off[1] + t->scale * t->spawn[1], t->off[2] + t->scale * t->spawn[2]};
        if (t->world && !(W.active && W.id == t->id)) {
            if (!g_promptOpen) prompt_open(t, now);  // как у родной платформы: окно с названием и «Вперёд!»
        } else {
            teleport(tr, sp);
            logf_("круг телепорта «%s»: на точку появления карты «%s»", hitObj->name.c_str(), t->name.c_str());
        }
    } else {
        logf_("круг телепорта «%s»: карта «%s» не найдена", hitObj->name.c_str(), d.c_str());
    }
}

/** Проверка, что объекты ещё живы (сцена могла смениться и уничтожить их). */
bool check_alive() {
    if (!F.get_active) return true;
    for (auto& kv : g_live)
        for (auto& L : kv.second) {
            if (!L.h) continue;
            void* go = target(L.h);
            bool ok = false;
            if (go && F.get_active) inv(F.get_active, go, nullptr, &ok);
            return ok;
        }
    return true;
}

void drop_all_live() {
    for (auto& kv : g_live) { for (auto& L : kv.second) drop_live(L); kv.second.clear(); }
}

// -------------------------------------------------------- состояние для редактора

void write_state(const std::string& cam) {
    std::string path = g_mapsDir + "/_state.txt";
    std::string tmp = g_mapsDir + "/.state.tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) return;
    fprintf(f, "status=%s\nmsg=%s\nscene=%s\nobjects=%d\nworld=%s\n", g_status.c_str(), g_msg.c_str(), g_scene.c_str(), g_liveCount,
            W.active ? W.id.c_str() : "");
    if (!cam.empty()) fprintf(f, "cam=%s\n", cam.c_str());
    fclose(f);
    rename(tmp.c_str(), path.c_str());
}

std::string read_scene() {
    if (!F.get_scene || !F.scene_name) return "";
    void* sc = inv(F.get_scene, nullptr);  // boxed Scene: единственное поле - int handle
    if (!sc) return "";
    int handle = *(const int*)obj_unbox(sc);
    void* a[1] = {&handle};
    return utf8(inv(F.scene_name, nullptr, a));  // статический Scene.GetNameInternal(int): без this-указателя
}

std::string read_camera() {
    if (!F.cam_main || !F.get_transform || !F.get_position || !F.get_forward) return "";
    void* cam = inv(F.cam_main, nullptr);
    if (!cam) return "";
    void* tr = inv(F.get_transform, cam);
    if (!tr) return "";
    void* p = inv(F.get_position, tr);
    void* f = inv(F.get_forward, tr);
    if (!p || !f) return "";
    const float* a = (const float*)obj_unbox(p);
    const float* b = (const float*)obj_unbox(f);
    char buf[200];
    snprintf(buf, sizeof buf, "%.3f %.3f %.3f %.3f %.3f %.3f", a[0], a[1], a[2], b[0], b[1], b[2]);
    return buf;
}

// ------------------------------------------------------------------- тик

long long now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
long long now_ms_fwd() { return now_ms(); }

/** Имя текущей комнаты Photon (для чата лаунчера): пишем в maps/_room, пусто = игрок не в комнате. */
void publish_room() {
    static void *pnK = nullptr, *getRoom = nullptr, *getName = nullptr;
    static bool tried = false;
    static std::string last = "?";
    if (!tried) {
        tried = true;
        pnK = bearite_find_class("Photon.Pun", "PhotonNetwork");
        getRoom = pnK ? bearite_il2.class_get_method_from_name(pnK, "get_CurrentRoom", 0) : nullptr;
        logf_("чат: PhotonNetwork=%d get_CurrentRoom=%d", pnK != nullptr, getRoom != nullptr);
    }
    if (!getRoom) return;
    std::string name;
    if (void* room = inv(getRoom, nullptr)) {
        if (!getName) {
            void* rk = obj_class(room);
            getName = rk ? bearite_il2.class_get_method_from_name(rk, "get_Name", 0) : nullptr;
        }
        if (getName) name = utf8(inv(getName, room));
    }
    if (name == last) return;
    last = name;
    std::string path = g_mapsDir + "/_room", tmp = g_mapsDir + "/.room.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) { fputs(name.c_str(), f); fclose(f); rename(tmp.c_str(), path.c_str()); }
    logf_("чат: комната «%s»", name.c_str());
}

/** Игроки комнаты Photon: maps/_players = «число\tмакс», дальше «актёр\tник\tсвой(0/1)\tхост(0/1)». Для списка TAB и мини-игр. */
void publish_players() {
    static void *pnK = nullptr, *getList = nullptr, *getRoom = nullptr, *getMax = nullptr;
    static bool tried = false;
    static std::string last = "?";
    if (!tried) {
        tried = true;
        pnK = bearite_find_class("Photon.Pun", "PhotonNetwork");
        getList = pnK ? bearite_il2.class_get_method_from_name(pnK, "get_PlayerList", 0) : nullptr;
        getRoom = pnK ? bearite_il2.class_get_method_from_name(pnK, "get_CurrentRoom", 0) : nullptr;
        logf_("игроки: get_PlayerList=%d", getList != nullptr);
    }
    if (!getList || !getRoom) return;
    std::string out;
    void* room = inv(getRoom, nullptr);
    if (room) {
        if (!getMax) { void* rk = obj_class(room); getMax = rk ? bearite_il2.class_get_method_from_name(rk, "get_MaxPlayers", 0) : nullptr; }
        int mx = 0;
        if (getMax) { void* r = inv(getMax, room); if (r) { void* ub = obj_unbox(r); mx = *(const uint8_t*)ub; if (mx == 0) mx = 0; } }
        void* arr = inv(getList, nullptr);
        uintptr_t n = arr ? arr_len(arr) : 0;
        if (n > 200) n = 200;
        std::string body;
        for (uintptr_t i = 0; i < n; ++i) {
            void* pl = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!pl) continue;
            void* pk = obj_class(pl);
            static void *gA = nullptr, *gN = nullptr, *gL = nullptr, *gM = nullptr;
            if (!gA && pk) { gA = bearite_il2.class_get_method_from_name(pk, "get_ActorNumber", 0); gN = bearite_il2.class_get_method_from_name(pk, "get_NickName", 0); gL = bearite_il2.class_get_method_from_name(pk, "get_IsLocal", 0); gM = bearite_il2.class_get_method_from_name(pk, "get_IsMasterClient", 0); logf_("игроки: get_IsMasterClient=%d", gM != nullptr); }
            int actor = 0, local = 0, master = 0;
            if (gA) if (void* r = inv(gA, pl)) actor = *(const int*)obj_unbox(r);
            if (gL) if (void* r = inv(gL, pl)) local = *(const uint8_t*)obj_unbox(r) ? 1 : 0;
            if (gM) if (void* r = inv(gM, pl)) master = *(const uint8_t*)obj_unbox(r) ? 1 : 0;
            std::string nick = gN ? utf8(inv(gN, pl)) : "";
            for (auto& ch : nick) if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
            body += std::to_string(actor) + "\t" + nick + "\t" + std::to_string(local) + "\t" + std::to_string(master) + "\n";
        }
        out = std::to_string((int)n) + "\t" + std::to_string(mx) + "\n" + body;
    }
    if (out == last) return;
    last = out;
    std::string path = g_mapsDir + "/_players", tmp = g_mapsDir + "/.players.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) { fputs(out.c_str(), f); fclose(f); rename(tmp.c_str(), path.c_str()); }
}

/** Позиции игроков комнаты в мировых координатах (для мини-игр): maps/_pos = «актёр\tник\tсвой\tx\ty\tz». Пишется, пока есть maps/_mg. */
void publish_positions(long long now) {
    static long long lastT = 0;
    if (now - lastT < 250) return;
    lastT = now;
    if (access((g_mapsDir + "/_mg").c_str(), F_OK) != 0) return;
    static void *npcT = nullptr, *pvT = nullptr, *pvK = nullptr, *getOwner = nullptr;
    if (!npcT) { npcT = type_of("", "NetworkPlayerController"); pvT = type_of("Photon.Pun", "PhotonView"); pvK = bearite_find_class("Photon.Pun", "PhotonView"); getOwner = pvK ? bearite_il2.class_get_method_from_name(pvK, "get_Owner", 0) : nullptr; }
    if (!npcT) return;
    void* arr = find_objects(npcT);
    uintptr_t n = arr ? arr_len(arr) : 0;
    std::string out;
    for (uintptr_t i = 0; i < n && i < 64; ++i) {
        void* c = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!c) continue;
        void* tr = inv(F.get_transform, c);
        void* pv = tr ? inv(F.get_position, tr) : nullptr;
        if (!pv) continue;
        float f3[3];
        memcpy(f3, obj_unbox(pv), sizeof f3);
        int actor = 0, local = 0;
        std::string nick;
        void* go = F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
        if (go && pvT && getOwner && F.get_component) {
            void* a[1] = {pvT};
            if (void* view = inv(F.get_component, go, a)) if (void* owner = inv(getOwner, view)) {
                void* pk = obj_class(owner);
                void *gA = bearite_il2.class_get_method_from_name(pk, "get_ActorNumber", 0), *gN = bearite_il2.class_get_method_from_name(pk, "get_NickName", 0), *gL = bearite_il2.class_get_method_from_name(pk, "get_IsLocal", 0);
                if (gA) if (void* r = inv(gA, owner)) actor = *(const int*)obj_unbox(r);
                if (gL) if (void* r = inv(gL, owner)) local = *(const uint8_t*)obj_unbox(r) ? 1 : 0;
                if (gN) nick = utf8(inv(gN, owner));
            }
        }
        for (auto& ch : nick) if (ch == '\t' || ch == '\n') ch = ' ';
        char buf[160];
        snprintf(buf, sizeof buf, "\t%d\t%.2f\t%.2f\t%.2f\n", local, f3[0], f3[1], f3[2]);
        out += std::to_string(actor) + "\t" + nick + buf;
    }
    std::string path = g_mapsDir + "/_pos", tmp = g_mapsDir + "/.pos.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) { fputs(out.c_str(), f); fclose(f); rename(tmp.c_str(), path.c_str()); }
}

/** Команды лаунчера (maps/_cmd): «enter\tid» — войти в мир-арену в текущей сцене, «exit», «tp\tx\ty\tz» — в координатах активного мира. */

/** Команды из лаунчера: «nick\tник», «create\tкод\tлимит», «join\tкод». Выполняются в потоке Unity (как и остальной мод). */
void photon_nick(const std::string& nick) {
    void* pnK = bearite_find_class("Photon.Pun", "PhotonNetwork");
    void* m = pnK ? bearite_il2.class_get_method_from_name(pnK, "set_NickName", 1) : nullptr;
    if (!m) { logf_("команда: ник не поставился, метода set_NickName нет"); return; }
    void* a[1] = {bearite_il2.string_new(nick.c_str())};
    inv(m, nullptr, a);
    logf_("команда: ник в Photon «%s»", nick.c_str());
}

/**
 * Ник игрока (maps/_nick) держим всё время. Игра сама ставит свой «bear#цифры» уже после подключения и при входе в комнату,
 * а игрок может сменить ник в настройках уже во время игры (файл _nick тогда переписывает чат). Поэтому файл читаем на каждом тике
 * (раз в ~500 мс), сверяем PhotonNetwork.NickName и, если он другой, возвращаем наш: Photon сам разошлёт новый ник остальным игрокам
 * (в списке игроков и над медведем, даже у тех, у кого нет Bearite). Если файла нет или он пуст, ничего не трогаем.
 */
void nick_tick() {
    static bool resolved = false;
    static void *getM = nullptr, *setM = nullptr;
    static std::string last;
    static int fixes = 0;
    std::string want;
    if (FILE* f = fopen((g_mapsDir + "/_nick").c_str(), "r")) { char b[64] = {0}; fread(b, 1, sizeof b - 1, f); fclose(f); want = b; }
    while (!want.empty() && (want.back() == '\n' || want.back() == '\r' || want.back() == ' ')) want.pop_back();
    if (!resolved) {
        resolved = true;
        void* pnK = bearite_find_class("Photon.Pun", "PhotonNetwork");
        if (pnK) {
            getM = bearite_il2.class_get_method_from_name(pnK, "get_NickName", 0);
            setM = bearite_il2.class_get_method_from_name(pnK, "set_NickName", 1);
        }
        logf_("ник: слежу за PhotonNetwork.NickName, метод чтения=%d записи=%d", getM != nullptr, setM != nullptr);
    }
    if (want != last) { last = want; logf_("ник: из файла «%s»", want.empty() ? "(не задан)" : want.c_str()); }
    if (want.empty() || !getM || !setM) return;
    void* cur = inv(getM, nullptr);
    if (cur && utf8(cur) == want) return;
    void* a[1] = {bearite_il2.string_new(want.c_str())};
    inv(setM, nullptr, a);
    if (++fixes <= 6) logf_("ник: у игры «%s», вернул «%s»", cur ? utf8(cur).c_str() : "", want.c_str());
}

void rp_command(const std::vector<std::string>& p);  // реплей: определён ниже, рядом с update()

// ---- материалы сцены для редактора карт: цвет и текстура (копия в PNG через RenderTexture, оригиналы не читаются)
void* sc_method(void* k, const char* n, int argc) { return k ? bearite_il2.class_get_method_from_name(k, n, argc) : nullptr; }

struct SceneMat { float c[3]; int tex; float a = 1.f; float st[4] = {1.f, 1.f, 0.f, 0.f}; };
/** Номер текстуры + 1000 × процент прозрачности (так прозрачность едет в старом формате файла). */
static int scene_enc(const SceneMat& m) { int t = (int)((1.f - m.a) * 100.f + 0.5f); if (t < 0) t = 0; if (t > 99) t = 99; return m.tex + 1000 * t; }

/** Сохраняет текстуру игры как maps/scene_tex/<idx>.png (не больше 128 px). */
bool scene_export_tex(void* tex, int idx) {
    static bool init = false;
    static void *getW, *getH, *getTmp, *relTmp, *blit, *setActive, *getActive, *readPx, *encode, *ctor2;
    if (!init) {
        init = true;
        void* texK = bearite_find_class("UnityEngine", "Texture");
        void* rtK = bearite_find_class("UnityEngine", "RenderTexture");
        void* grK = bearite_find_class("UnityEngine", "Graphics");
        void* icK = bearite_find_class("UnityEngine", "ImageConversion");
        getW = sc_method(texK, "get_width", 0);
        getH = sc_method(texK, "get_height", 0);
        getTmp = rtK ? find_method_types(rtK, "GetTemporary", {"Int32", "Int32"}) : nullptr;
        relTmp = rtK ? find_method_types(rtK, "ReleaseTemporary", {"RenderTexture"}) : nullptr;
        setActive = rtK ? find_method_types(rtK, "set_active", {"RenderTexture"}) : nullptr;
        getActive = sc_method(rtK, "get_active", 0);
        blit = grK ? find_method_types(grK, "Blit", {"Texture", "RenderTexture"}) : nullptr;
        readPx = F.tex2d ? find_method_types(F.tex2d, "ReadPixels", {"Rect", "Int32", "Int32"}) : nullptr;
        ctor2 = F.tex2d ? find_method_types(F.tex2d, ".ctor", {"Int32", "Int32"}) : nullptr;
        encode = icK ? find_method_types(icK, "EncodeToPNG", {"Texture2D"}) : nullptr;
        logf_("экспорт текстур сцены: w=%d h=%d tmp=%d rel=%d blit=%d act=%d read=%d ctor=%d png=%d", getW != 0, getH != 0, getTmp != 0, relTmp != 0, blit != 0,
              setActive != 0, readPx != 0, ctor2 != 0, encode != 0);
    }
    if (!getW || !getH || !getTmp || !relTmp || !blit || !setActive || !getActive || !readPx || !ctor2 || !encode || !obj_new || !F.tex2d) return false;
    void* wv = inv(getW, tex);
    void* hv = inv(getH, tex);
    if (!wv || !hv) return false;
    int w = *(const int*)obj_unbox(wv), h = *(const int*)obj_unbox(hv);
    if (w < 1 || h < 1) return false;
    int sw = w < 512 ? w : 512, sh = h < 512 ? h : 512;
    void* ga[2] = {&sw, &sh};
    void* rt = inv(getTmp, nullptr, ga);
    if (!rt) return false;
    void* ba[2] = {tex, rt};
    inv(blit, nullptr, ba);
    void* prev = inv(getActive, nullptr);
    void* sa[1] = {rt};
    inv(setActive, nullptr, sa);
    bool ok = false;
    void* t2 = obj_new(F.tex2d);
    void* bytes = nullptr;
    if (t2) {
        void* ca[2] = {&sw, &sh};
        inv(ctor2, t2, ca, &ok);
        if (ok) {
            struct { float x, y, w, h; } rc{0.f, 0.f, (float)sw, (float)sh};
            int z = 0;
            void* pa[3] = {&rc, &z, &z};
            inv(readPx, t2, pa, &ok);
            if (ok) { void* ea[1] = {t2}; bytes = inv(encode, nullptr, ea); }
        }
    }
    void* ra[1] = {prev};
    inv(setActive, nullptr, ra);
    void* la[1] = {rt};
    inv(relTmp, nullptr, la);
    if (t2 && F.destroy) { void* da[1] = {t2}; inv(F.destroy, nullptr, da); }
    if (!bytes) return false;
    uintptr_t n = arr_len(bytes);
    if (n < 16 || n > 4000000) return false;
    mkdir((g_mapsDir + "/scene_tex").c_str(), 0775);
    std::string path = g_mapsDir + "/scene_tex/" + std::to_string(idx) + ".png";
    FILE* fp = fopen(path.c_str(), "wb");
    if (!fp) return false;
    fwrite(arr_elem(bytes, 1, 0), 1, n, fp);
    fclose(fp);
    return true;
}

/** Геометрия сцены для редактора карт: maps/_scene = «центр x y z, полуразмеры x y z» (мировые координаты) каждого включённого рендерера. */
/** Меши сцены для редактора: геометрия (если игра оставила её читаемой) копится в blob'ах и пишется в maps/_meshes. */
struct MeshApi {
    bool init = false;
    void *compGet = nullptr, *tMF = nullptr, *mfShared = nullptr, *isReadable = nullptr, *verts = nullptr, *tris = nullptr, *uv = nullptr, *l2w = nullptr;
    void *subCount = nullptr, *idxStart = nullptr, *idxCount = nullptr, *sharedMats = nullptr;
    void *tSMR = nullptr, *smrShared = nullptr;   // SkinnedMeshRenderer: геометрия в базовой позе
    void* vcount = nullptr;
    void *isBatch = nullptr, *batchStart = nullptr;   // Renderer: статический батчинг (вершины уже в мировых координатах)
};
struct MeshMiss { int blob; std::string name; int vcount; int nsub; };
std::vector<MeshMiss> g_meshMiss;   // закрытые от чтения меши: редактор достаёт их геометрию из файлов игры по имени
std::vector<std::string> g_meshBlobs;
std::vector<int> g_meshSubs;       // число подмешей (материалов) у каждого blob'а
std::map<int, int> g_meshIdx;      // id меша игры -> номер blob'а (-1 = нечитаем или слишком большой)
size_t g_meshBytes = 0;
int g_meshBad = 0, g_meshBig = 0;

int mesh_blob(MeshApi& M, void* mesh) {
    int id = inst_id(mesh);
    auto it = g_meshIdx.find(id);
    if (it != g_meshIdx.end()) return it->second;
    int res = -1;
    do {
        if (M.isReadable) {
            void* r = inv(M.isReadable, mesh);
            if (!r || !*(const uint8_t*)obj_unbox(r)) {
                ++g_meshBad;
                // заглушка без вершин: объект остаётся в сцене, геометрию подставит редактор из файлов игры
                int nsub = 0;
                std::vector<int32_t> sub;
                if (M.subCount && M.idxStart && M.idxCount) {
                    if (void* sc = inv(M.subCount, mesh)) nsub = *(const int*)obj_unbox(sc);
                    if (nsub < 0 || nsub > 16) nsub = 0;
                    for (int k = 0; k < nsub; ++k) {
                        void* ka[1] = {&k};
                        void* a = inv(M.idxStart, mesh, ka); void* c = inv(M.idxCount, mesh, ka);
                        if (!a || !c) { nsub = 0; sub.clear(); break; }
                        sub.push_back(*(const int*)obj_unbox(a)); sub.push_back(*(const int*)obj_unbox(c));
                    }
                }
                int vc = 0;
                if (M.vcount) if (void* v = inv(M.vcount, mesh)) vc = *(const int*)obj_unbox(v);
                std::string b;
                int32_t h[2] = {0, 0};
                b.append((const char*)h, 8);
                int32_t ns = nsub; b.append((const char*)&ns, 4);
                if (nsub) b.append((const char*)sub.data(), sub.size() * 4);
                g_meshSubs.push_back(nsub);
                g_meshBlobs.push_back(std::move(b));
                res = (int)g_meshBlobs.size() - 1;
                g_meshMiss.push_back({res, name_of(mesh), vc, nsub});
                break;
            }
        }
        bool ok = true;
        void* va = inv(M.verts, mesh, nullptr, &ok);
        if (!ok || !va) { ++g_meshBad; break; }
        void* ta = inv(M.tris, mesh, nullptr, &ok);
        if (!ok || !ta) { ++g_meshBad; break; }
        void* ua = M.uv ? inv(M.uv, mesh, nullptr, &ok) : nullptr;
        uintptr_t nv = arr_len(va), ni = arr_len(ta), nu = ua ? arr_len(ua) : 0;
        if (nv < 3 || ni < 3 || nv > 20000 || ni > 40000 || g_meshBytes > 48u * 1024 * 1024) { ++g_meshBig; break; }
        std::string b;
        int32_t h[2] = {(int32_t)nv, (int32_t)ni};
        b.append((const char*)h, 8);
        b.append((const char*)arr_elem(va, 12, 0), nv * 12);
        if (nu == nv) b.append((const char*)arr_elem(ua, 8, 0), nv * 8); else b.append(nv * 8, '\0');
        b.append((const char*)arr_elem(ta, 4, 0), ni * 4);
        // подмеши: у каждого свой материал (начало и число индексов)
        int nsub = 0;
        std::vector<int32_t> sub;
        if (M.subCount && M.idxStart && M.idxCount) {
            if (void* sc = inv(M.subCount, mesh)) nsub = *(const int*)obj_unbox(sc);
            if (nsub < 0 || nsub > 16) nsub = 0;
            for (int k = 0; k < nsub; ++k) {
                void* ka[1] = {&k};
                void* a = inv(M.idxStart, mesh, ka); void* c = inv(M.idxCount, mesh, ka);
                if (!a || !c) { nsub = 0; sub.clear(); break; }
                sub.push_back(*(const int*)obj_unbox(a)); sub.push_back(*(const int*)obj_unbox(c));
            }
        }
        int32_t ns = nsub;
        b.append((const char*)&ns, 4);
        if (nsub) b.append((const char*)sub.data(), sub.size() * 4);
        g_meshSubs.push_back(nsub);
        g_meshBytes += b.size();
        g_meshBlobs.push_back(std::move(b));
        res = (int)g_meshBlobs.size() - 1;
    } while (false);
    g_meshIdx[id] = res;
    return res;
}

void dump_scene() {
    if (!F.type_renderer || !F.rend_bounds) { logf_("сцена для редактора: у игры нет Renderer.bounds"); return; }
    void* arr = find_objects(F.type_renderer);
    if (!arr) { logf_("сцена для редактора: рендереры не найдены"); return; }
    uintptr_t cnt = arr_len(arr);
    if (cnt > 200000) cnt = 200000;
    static void* rdK = bearite_find_class("UnityEngine", "Renderer");
    static void* getShared = rdK ? bearite_il2.class_get_method_from_name(rdK, "get_sharedMaterial", 0) : nullptr;
    static void* getCol = F.mat_class ? find_method_types(F.mat_class, "GetColor", {"String"}) : nullptr;
    static void* getTex = F.mat_class ? find_method_types(F.mat_class, "GetTexture", {"String"}) : nullptr;
    static void* getScl = F.mat_class ? find_method_types(F.mat_class, "GetTextureScale", {"String"}) : nullptr;
    static void* getOfs = F.mat_class ? find_method_types(F.mat_class, "GetTextureOffset", {"String"}) : nullptr;
    static void* getQueue = F.mat_class ? bearite_il2.class_get_method_from_name(F.mat_class, "get_renderQueue", 0) : nullptr;
    static std::map<int, int> texIdx;       // id текстуры игры -> номер файла scene_tex/N.png (0 = не вышло)
    static int texNext = 1;
    static MeshApi M;
    if (!M.init) {
        M.init = true;
        void* compK = bearite_find_class("UnityEngine", "Component");
        void* mfK = bearite_find_class("UnityEngine", "MeshFilter");
        void* meshK = bearite_find_class("UnityEngine", "Mesh");
        void* trK = bearite_find_class("UnityEngine", "Transform");
        M.compGet = compK ? find_method_types(compK, "GetComponent", {"Type"}) : nullptr;
        M.tMF = type_of("UnityEngine", "MeshFilter");
        M.mfShared = sc_method(mfK, "get_sharedMesh", 0);
        M.isReadable = sc_method(meshK, "get_isReadable", 0);
        M.verts = sc_method(meshK, "get_vertices", 0);
        M.tris = sc_method(meshK, "get_triangles", 0);
        M.uv = sc_method(meshK, "get_uv", 0);
        M.l2w = sc_method(trK, "get_localToWorldMatrix", 0);
        M.subCount = sc_method(meshK, "get_subMeshCount", 0);
        M.vcount = sc_method(meshK, "get_vertexCount", 0);
        M.idxStart = meshK ? find_method_types(meshK, "GetIndexStart", {"Int32"}) : nullptr;
        M.idxCount = meshK ? find_method_types(meshK, "GetIndexCount", {"Int32"}) : nullptr;
        M.tSMR = type_of("UnityEngine", "SkinnedMeshRenderer");
        { void* sk = bearite_find_class("UnityEngine", "SkinnedMeshRenderer"); M.smrShared = sk ? bearite_il2.class_get_method_from_name(sk, "get_sharedMesh", 0) : nullptr; }
        { void* rk0 = bearite_find_class("UnityEngine", "Renderer"); M.isBatch = rk0 ? bearite_il2.class_get_method_from_name(rk0, "get_isPartOfStaticBatch", 0) : nullptr; M.batchStart = rk0 ? bearite_il2.class_get_method_from_name(rk0, "get_subMeshStartIndex", 0) : nullptr; }
        { void* rk = bearite_find_class("UnityEngine", "Renderer"); M.sharedMats = sc_method(rk, "get_sharedMaterials", 0); }
        logf_("меши сцены: GetComponent=%d MeshFilter=%d sharedMesh=%d isReadable=%d vertices=%d triangles=%d uv=%d l2w=%d", M.compGet != 0, M.tMF != 0, M.mfShared != 0,
              M.isReadable != 0, M.verts != 0, M.tris != 0, M.uv != 0, M.l2w != 0);
    }
    bool meshOk = M.compGet && M.tMF && M.mfShared && M.verts && M.tris && M.l2w;
    std::string inst, names;
    int withMesh = 0;
    std::map<int, SceneMat> mats;
    bool oc = g_crumbs;
    g_crumbs = false;
    std::string out;
    int n = 0, exported = 0, withTex = 0;
    int texLimit = 150;
    auto matInfo = [&](void* mat) -> SceneMat {
        SceneMat sm{{0.72f, 0.7f, 0.66f}, 0};
        int mid = inst_id(mat);
        auto it = mats.find(mid);
        if (it != mats.end()) return it->second;
        const char* colProp = mat_has(mat, "_BaseColor") ? "_BaseColor" : (mat_has(mat, "_Color") ? "_Color" : nullptr);
        if (colProp && getCol) {
            void* a[1] = {bearite_il2.string_new(colProp)};
            if (void* cv = inv(getCol, mat, a)) {
                const float* c = (const float*)obj_unbox(cv); sm.c[0] = c[0]; sm.c[1] = c[1]; sm.c[2] = c[2];
                // прозрачность берём только у материалов из очереди прозрачных (стекло, вода), у остальных альфа цвета бывает служебной
                bool transparent = false;
                if (getQueue) if (void* qv = inv(getQueue, mat)) transparent = *(const int*)obj_unbox(qv) >= 3000;
                if (transparent) sm.a = c[3] < 0.f ? 0.f : (c[3] > 1.f ? 1.f : c[3]);
            }
        }
        const char* texProp = mat_has(mat, "_BaseMap") ? "_BaseMap" : (mat_has(mat, "_MainTex") ? "_MainTex" : nullptr);
        if (texProp && getTex) {
            void* a[1] = {bearite_il2.string_new(texProp)};
            if (void* tx = inv(getTex, mat, a)) {
                int tid = inst_id(tx);
                auto ti = texIdx.find(tid);
                if (ti == texIdx.end()) {
                    int idx = 0;
                    if (exported < texLimit && scene_export_tex(tx, texNext)) { idx = texNext++; ++exported; }
                    ti = texIdx.emplace(tid, idx).first;
                }
                sm.tex = ti->second;
                if (getScl) if (void* v = inv(getScl, mat, a)) memcpy(sm.st, obj_unbox(v), 8);
                if (getOfs) if (void* v = inv(getOfs, mat, a)) memcpy(sm.st + 2, obj_unbox(v), 8);
            }
        }
        mats[mid] = sm;
        return sm;
    };
    for (uintptr_t i = 0; i < cnt && n < 6000; ++i) {
        void* o = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!o) continue;
        if (F.rend_get_enabled) { void* r = inv(F.rend_get_enabled, o); if (r && !*(const uint8_t*)obj_unbox(r)) continue; }
        void* bb = inv(F.rend_bounds, o);
        if (!bb) continue;
        float f[6];
        memcpy(f, obj_unbox(bb), sizeof f);
        if (f[3] > 150.f || f[4] > 150.f || f[5] > 150.f) continue;                 // небо, вода и прочее «на весь мир»
        if (f[3] < 0.03f && f[4] < 0.03f && f[5] < 0.03f) continue;                 // пылинки и частицы
        if (F.get_transform) if (void* tr = inv(F.get_transform, o)) {
            std::string nm = name_of(tr);
            if (nm == "Shadow" || nm.rfind("Footstep", 0) == 0 || nm.rfind("Jump VFX", 0) == 0 || nm.rfind("Bearite/", 0) == 0) continue;
        }
        SceneMat sm{{0.72f, 0.7f, 0.66f}, 0};
        void* mat = getShared ? inv(getShared, o) : nullptr;
        if (mat) sm = matInfo(mat);
        if (sm.tex) ++withTex;
        if (meshOk) {
            void* ta[1] = {M.tMF};
            void* mf = inv(M.compGet, o, ta);
            void* mesh = mf ? inv(M.mfShared, mf) : nullptr;
            if (!mesh && M.tSMR && M.smrShared) {
                void* sa[1] = {M.tSMR};
                if (void* sm = inv(M.compGet, o, sa)) mesh = inv(M.smrShared, sm);
            }
            int mi = mesh ? mesh_blob(M, mesh) : -1;
            void* tr2 = F.get_transform ? inv(F.get_transform, o) : nullptr;
            void* mv = (mi >= 0 && tr2) ? inv(M.l2w, tr2) : nullptr;
            if (mv) {
                float m[16];
                memcpy(m, obj_unbox(mv), sizeof m);
                // статический батчинг: вершины общего меша уже в мире, матрица рендерера не применяется, рисуется только его диапазон подмешей
                bool batched = false; int bFirst = 0;
                if (M.isBatch) if (void* bv = inv(M.isBatch, o)) batched = *(const uint8_t*)obj_unbox(bv) != 0;
                if (batched) {
                    if (M.batchStart) if (void* sv = inv(M.batchStart, o)) bFirst = *(const int*)obj_unbox(sv);
                    for (int q = 0; q < 16; ++q) m[q] = (q % 5 == 0) ? 1.f : 0.f;
                }
                char il[9000];
                int k = snprintf(il, sizeof il, "%d %d", n, mi);
                for (int q = 0; q < 16 && k < (int)sizeof il - 20; ++q) k += snprintf(il + k, sizeof il - k, " %.5g", m[q]);
                // материалы подмешей: r g b номер_текстуры
                int nsub = g_meshSubs[mi];
                if (nsub > 0 && M.sharedMats) {
                    void* marr = inv(M.sharedMats, o);
                    uintptr_t nm = marr ? arr_len(marr) : 0;
                    for (int q = 0; q < nsub && k < (int)sizeof il - 110; ++q) {
                        SceneMat sq = sm;
                        if (batched) {
                            int rel = q - bFirst;
                            if (rel < 0 || rel >= (int)nm) {   // подмеш чужого рендерера
                                k += snprintf(il + k, sizeof il - k, " 0 0 0 100000 1 1 0 0");
                                continue;
                            }
                            void* mq = *(void**)arr_elem(marr, sizeof(void*), rel); if (mq) sq = matInfo(mq);
                        } else if (nm > 0) { void* mq = *(void**)arr_elem(marr, sizeof(void*), q < (int)nm ? q : nm - 1); if (mq) sq = matInfo(mq); }
                        k += snprintf(il + k, sizeof il - k, " %.3f %.3f %.3f %d %.4g %.4g %.4g %.4g", sq.c[0], sq.c[1], sq.c[2], scene_enc(sq), sq.st[0], sq.st[1], sq.st[2], sq.st[3]);
                    }
                }
                inst += il; inst += '\n';
                { std::string nn = name_of(tr2); for (char& ch : nn) if (ch == '\t' || ch == '\n') ch = ' '; names += std::to_string(n) + "\t" + nn + "\n"; }
                ++withMesh;
            }
        }
        char line[200];
        snprintf(line, sizeof line, "%.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %d\n", f[0], f[1], f[2], f[3], f[4], f[5], sm.c[0], sm.c[1], sm.c[2], scene_enc(sm));
        out += line;
        ++n;
    }
    g_crumbs = oc;
    std::string path = g_mapsDir + "/_scene", tmp = g_mapsDir + "/.scene.tmp";
    if (FILE* fp = fopen(tmp.c_str(), "w")) { fputs(out.c_str(), fp); fclose(fp); rename(tmp.c_str(), path.c_str()); }
    if (F.find_all && F.get_parent && F.get_gameobject && F.get_comps_children && F.type_renderer) {
        // все корневые объекты с видом, что есть в памяти (в том числе выключенные и заготовки): каталог моделей шире, чем текущий уровень
        std::string all; std::unordered_set<std::string> seen;
        void* ta[1] = {g_typeTransform};
        if (void* arrAll = inv(F.find_all, nullptr, ta)) {
            uintptr_t m = arr_len(arrAll);
            if (m > 200000) m = 200000;
            int kept = 0;
            for (uintptr_t i = 0; i < m && kept < 4000; ++i) {
                void* tr = *(void**)arr_elem(arrAll, sizeof(void*), i);
                if (!tr || inv(F.get_parent, tr)) continue;
                std::string nn = name_of(tr);
                if (nn.empty() || nn.rfind("Bearite", 0) == 0 || !seen.insert(nn).second) continue;
                void* go2 = inv(F.get_gameobject, tr);
                if (!go2) continue;
                uint8_t inc = 1; void* ra[2] = {F.type_renderer, &inc};
                void* rs = inv(F.get_comps_children, go2, ra);
                if (!rs || arr_len(rs) == 0) continue;
                for (char& ch : nn) if (ch == '\t' || ch == '\n') ch = ' ';
                all += nn; all += '\n'; ++kept;
            }
            logf_("модели в памяти игры: %d", kept);
        }
        std::string ap = g_mapsDir + "/_props_all", apt = g_mapsDir + "/.props_all.tmp";
        if (FILE* fp = fopen(apt.c_str(), "w")) { fputs(all.c_str(), fp); fclose(fp); rename(apt.c_str(), ap.c_str()); }
    }
    if (meshOk) {
        std::string mt = g_mapsDir + "/_meshes", mtmp = g_mapsDir + "/.meshes.tmp", it2 = g_mapsDir + "/_scene_inst", itmp = g_mapsDir + "/.scene_inst.tmp";
        if (FILE* fp = fopen(mtmp.c_str(), "wb")) {
            int32_t cntb = (int32_t)g_meshBlobs.size();
            fwrite(&cntb, 4, 1, fp);
            for (const auto& b : g_meshBlobs) fwrite(b.data(), 1, b.size(), fp);
            fclose(fp); rename(mtmp.c_str(), mt.c_str());
        }
        if (FILE* fp = fopen(itmp.c_str(), "w")) { fputs(inst.c_str(), fp); fclose(fp); rename(itmp.c_str(), it2.c_str()); }
        {
            std::string np = g_mapsDir + "/_scene_names", npt = g_mapsDir + "/.scene_names.tmp";
            if (FILE* fp = fopen(npt.c_str(), "w")) { fputs(names.c_str(), fp); fclose(fp); rename(npt.c_str(), np.c_str()); }
        }
        {
            std::string miss;
            for (const auto& mm : g_meshMiss) {
                std::string nm = mm.name; for (char& ch : nm) if (ch == '\t' || ch == '\n') ch = ' ';
                char ln[64]; snprintf(ln, sizeof ln, "%d\t%d\t%d\t", mm.blob, mm.vcount, mm.nsub);
                miss += ln; miss += nm; miss += '\n';
            }
            std::string mp = g_mapsDir + "/_meshmiss", mpt = g_mapsDir + "/.meshmiss.tmp";
            if (FILE* fp = fopen(mpt.c_str(), "w")) { fputs(miss.c_str(), fp); fclose(fp); rename(mpt.c_str(), mp.c_str()); }
        }
        logf_("меши сцены: у %d объектов есть геометрия, уникальных мешей %d (нечитаемых %d, слишком больших %d), %d КБ", withMesh, (int)g_meshBlobs.size(), g_meshBad, g_meshBig, (int)(g_meshBytes / 1024));
    }
    logf_("сцена для редактора: рендереров %d из %d, с текстурой %d, текстур выгружено сейчас %d, всего %d", n, (int)cnt, withTex, exported, (int)texIdx.size());
}

/** «Реальный вид» для редактора карт: рендерим настоящую сцену игры из камеры редактора (Camera.main на один кадр переставляется и возвращается) в maps/_view.jpg. */
void render_view(float px, float py, float pz, float pitch, float yaw, float fov, int w, int h) {
    static bool init = false;
    static void *camK, *getFov, *setFov, *getTT, *setTT, *render, *getRot, *setRot;
    static void *rtK, *getTmp, *relTmp, *setActive, *getActive, *readPx, *ctor2, *encode;
    if (!init) {
        init = true;
        camK = bearite_find_class("UnityEngine", "Camera");
        void* trK = bearite_find_class("UnityEngine", "Transform");
        void* icK = bearite_find_class("UnityEngine", "ImageConversion");
        rtK = bearite_find_class("UnityEngine", "RenderTexture");
        getFov = sc_method(camK, "get_fieldOfView", 0); setFov = sc_method(camK, "set_fieldOfView", 1);
        getTT = sc_method(camK, "get_targetTexture", 0); setTT = sc_method(camK, "set_targetTexture", 1);
        render = sc_method(camK, "Render", 0);
        getRot = sc_method(trK, "get_rotation", 0); setRot = sc_method(trK, "set_rotation", 1);
        getTmp = rtK ? find_method_types(rtK, "GetTemporary", {"Int32", "Int32", "Int32"}) : nullptr;
        relTmp = rtK ? find_method_types(rtK, "ReleaseTemporary", {"RenderTexture"}) : nullptr;
        setActive = rtK ? find_method_types(rtK, "set_active", {"RenderTexture"}) : nullptr;
        getActive = sc_method(rtK, "get_active", 0);
        readPx = F.tex2d ? find_method_types(F.tex2d, "ReadPixels", {"Rect", "Int32", "Int32"}) : nullptr;
        ctor2 = F.tex2d ? find_method_types(F.tex2d, ".ctor", {"Int32", "Int32"}) : nullptr;
        encode = icK ? find_method_types(icK, "EncodeToJPG", {"Texture2D", "Int32"}) : nullptr;
        logf_("реальный вид: fov=%d/%d tt=%d/%d render=%d rot=%d/%d tmp=%d rel=%d act=%d/%d read=%d ctor=%d jpg=%d", getFov != 0, setFov != 0, getTT != 0, setTT != 0, render != 0,
              getRot != 0, setRot != 0, getTmp != 0, relTmp != 0, setActive != 0, getActive != 0, readPx != 0, ctor2 != 0, encode != 0);
    }
    if (!F.cam_main || !F.get_transform || !F.get_position || !F.set_position || !F.set_euler || !getFov || !setFov || !getTT || !setTT || !render || !getRot || !setRot ||
        !getTmp || !relTmp || !setActive || !getActive || !readPx || !ctor2 || !encode || !obj_new || !F.tex2d) return;
    if (w < 16 || h < 16 || w > 1280 || h > 1280) return;
    void* cam = inv(F.cam_main, nullptr);
    void* tr = cam ? inv(F.get_transform, cam) : nullptr;
    if (!tr) return;
    // запоминаем состояние игровой камеры
    V3 oldPos{}; float oldRot[4] = {0, 0, 0, 1}; float oldFov = 60.f;
    void* pv = inv(F.get_position, tr); if (!pv) return;
    memcpy(&oldPos, obj_unbox(pv), sizeof oldPos);
    if (void* r = inv(getRot, tr)) memcpy(oldRot, obj_unbox(r), sizeof oldRot);
    if (void* r = inv(getFov, cam)) oldFov = *(const float*)obj_unbox(r);
    void* oldTT = inv(getTT, cam);
    int ww = w, hh = h, depth = 24;
    void* ga[3] = {&ww, &hh, &depth};
    void* rt = inv(getTmp, nullptr, ga);
    if (!rt) return;
    V3 np{px, py, pz}, eu{pitch, yaw, 0.f};
    { void* a[1] = {&np}; inv(F.set_position, tr, a); }
    { void* a[1] = {&eu}; inv(F.set_euler, tr, a); }
    { void* a[1] = {&fov}; inv(setFov, cam, a); }
    { void* a[1] = {rt}; inv(setTT, cam, a); }
    bool ok1 = true;
    inv(render, cam, nullptr, &ok1);
    { void* a[1] = {oldTT}; inv(setTT, cam, a); }
    { void* a[1] = {&oldPos}; inv(F.set_position, tr, a); }
    { void* a[1] = {oldRot}; inv(setRot, tr, a); }
    { void* a[1] = {&oldFov}; inv(setFov, cam, a); }
    void* prev = inv(getActive, nullptr);
    { void* a[1] = {rt}; inv(setActive, nullptr, a); }
    bool ok = false;
    void* t2 = obj_new(F.tex2d);
    void* bytes = nullptr;
    if (ok1 && t2) {
        void* ca[2] = {&ww, &hh};
        inv(ctor2, t2, ca, &ok);
        if (ok) {
            struct { float x, y, w, h; } rc{0.f, 0.f, (float)ww, (float)hh};
            int z = 0;
            void* pa[3] = {&rc, &z, &z};
            inv(readPx, t2, pa, &ok);
            int q = 72;
            if (ok) { void* ea[2] = {t2, &q}; bytes = inv(encode, nullptr, ea); }
        }
    }
    { void* a[1] = {prev}; inv(setActive, nullptr, a); }
    { void* a[1] = {rt}; inv(relTmp, nullptr, a); }
    if (t2 && F.destroy) { void* da[1] = {t2}; inv(F.destroy, nullptr, da); }
    if (!bytes) { logf_("реальный вид: не удалось получить картинку"); return; }
    uintptr_t n = arr_len(bytes);
    if (n < 16 || n > 3000000) return;
    std::string path = g_mapsDir + "/_view.jpg", tmp = g_mapsDir + "/.view.tmp";
    if (FILE* fp = fopen(tmp.c_str(), "wb")) { fwrite(arr_elem(bytes, 1, 0), 1, n, fp); fclose(fp); rename(tmp.c_str(), path.c_str()); }
}

void cmd_poll() {
    std::string path = g_mapsDir + "/_cmd";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;
    std::string text;
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    fclose(f);
    unlink(path.c_str());
    size_t st = 0;
    while (st < text.size()) {
        size_t e = text.find('\n', st);
        if (e == std::string::npos) e = text.size();
        auto parts = split_tab(text.substr(st, e - st));
        st = e + 1;
        if (parts.empty()) continue;
        if (parts[0] == "nick" && parts.size() >= 2) { photon_nick(parts[1]); continue; }
        if (parts[0] == "scene") { dump_scene(); continue; }
        if (parts[0] == "view" && parts.size() >= 8) {
            render_view(num(parts[1], 0), num(parts[2], 0), num(parts[3], 0), num(parts[4], 0), num(parts[5], 0), num(parts[6], 60), (int)num(parts[7], 0), (int)num(parts[8 < parts.size() ? 8 : 7], 0));
            continue;
        }
        if (parts[0] == "rp" && parts.size() >= 2) { rp_command(parts); continue; }
        if (parts[0] == "enter" && parts.size() >= 2) {
            if (const MapSpec* t = find_spec(parts[1])) {
                g_inPlace = true;
                g_noReturnLoad = true;
                g_pending = V3{t->off[0] + t->scale * t->spawn[0], t->off[1] + t->scale * t->spawn[1], t->off[2] + t->scale * t->spawn[2]};
                g_hasPending = true;
                g_worldRt = t->id;
                refresh_world_want();
                logf_("команда: вход в арену «%s» (в текущей сцене)", t->name.c_str());
            } else logf_("команда: арена «%s» не найдена", parts[1].c_str());
        } else if (parts[0] == "exit") {
            g_inPlace = false;
            if (W.active) { g_worldRt = "@exit"; refresh_world_want(); logf_("команда: выход из арены"); }
        } else if (parts[0] == "tp" && parts.size() >= 4 && W.active && W.player) {
            if (const MapSpec* t = find_spec(W.id)) {
                V3 v{t->off[0] + t->scale * num(parts[1], 0), t->off[1] + t->scale * num(parts[2], 0), t->off[2] + t->scale * num(parts[3], 0)};
                if (void* tr = target(W.player)) teleport(tr, v);
            }
        }
    }
}


// ---------------------------------------------------------------- Photon: ник с главной страницы
uint8_t (*o_connect_settings)(const void*) = nullptr;
uint8_t h_connect_settings(const void* mi) {
    // ник, который игрок задал на главной странице лаунчера (maps/_nick); без файла игра работает как обычно
    try {
        std::string nick;
        if (FILE* f = fopen((g_mapsDir + "/_nick").c_str(), "r")) { char b[64] = {0}; fread(b, 1, sizeof b - 1, f); fclose(f); nick = b; }
        while (!nick.empty() && (nick.back() == '\n' || nick.back() == '\r' || nick.back() == ' ')) nick.pop_back();
        if (!nick.empty()) photon_nick(nick);
    } catch (...) {}
    return o_connect_settings ? o_connect_settings(mi) : 0;
}

int read_room_limit();
bool set_room_max(void* opts) {
    std::string v;
    if (FILE* f = fopen((g_mapsDir + "/_maxplayers").c_str(), "r")) { char b[32] = {0}; fread(b, 1, sizeof b - 1, f); fclose(f); v = b; }
    if (v.empty() || !opts) return false;
    int mx = atoi(v.c_str());
    if (mx <= 0) return false;   // 0 или пусто — лимит игры
    if (mx > 4) mx = 4;          // игра разрешает не больше 4 (иначе «Max Players … limit:4»)
    void* k = obj_class(opts);
    static void *fieldFn = nullptr, *offFn = nullptr, *ftypeFn = nullptr, *tnameFn = nullptr;
    if (!fieldFn) {
        fieldFn = A->il2cpp_symbol("il2cpp_class_get_field_from_name");
        offFn = A->il2cpp_symbol("il2cpp_field_get_offset");
        ftypeFn = A->il2cpp_symbol("il2cpp_field_get_type");
        tnameFn = A->il2cpp_symbol("il2cpp_type_get_name");
    }
    if (!k || !fieldFn || !offFn) return false;
    for (const char* nm : {"MaxPlayers", "maxPlayers"}) {
        void* fl = reinterpret_cast<void* (*)(void*, const char*)>(fieldFn)(k, nm);
        if (!fl) continue;
        int off = reinterpret_cast<int (*)(void*)>(offFn)(fl);
        std::string tn;
        if (ftypeFn && tnameFn) if (void* ft = reinterpret_cast<void* (*)(void*)>(ftypeFn)(fl)) { const char* c = reinterpret_cast<const char* (*)(void*)>(tnameFn)(ft); if (c) tn = c; }
        char* base = (char*)opts + off;
        if (tn == "System.Byte" || tn == "System.SByte") *(uint8_t*)base = (uint8_t)mx;
        else if (tn == "System.Int32") *(int32_t*)base = mx;
        else if (tn == "System.Int16") *(int16_t*)base = (int16_t)mx;
        else { logf_("лимит комнаты: поле %s типа %s не поддерживается", nm, tn.c_str()); return false; }
        logf_("лимит игроков комнаты: поле %s (%s) = %d", nm, tn.c_str(), mx);
        return true;
    }
    logf_("лимит комнаты: поля MaxPlayers у RoomOptions нет");
    return false;
}
int read_room_limit() {
    std::string v;
    if (FILE* f = fopen((g_mapsDir + "/_maxplayers").c_str(), "r")) { char b[32] = {0}; fread(b, 1, sizeof b - 1, f); fclose(f); v = b; }
    if (v.empty()) return -1;
    int mx = atoi(v.c_str());
    // сервер Photon игры не принимает комнаты больше 4 игроков («Max Players Peer Room value is too big, limit:4»):
    // выше лимита, 0 и мусор не трогаем, переопределяем только 1..3
    return mx <= 0 ? -1 : (mx > 4 ? 4 : mx);
}
void (*o_ro_max_b)(void*, uint32_t, const void*) = nullptr;
void h_ro_max_b(void* self, uint32_t v, const void* mi) {
    int mx = read_room_limit();
    if (mx >= 0 && (v & 0xFF) != (uint32_t)mx) { logf_("лимит игроков: игра ставила %u, ставлю %d", v & 0xFF, mx); v = (uint32_t)mx; }
    if (o_ro_max_b) o_ro_max_b(self, v, mi);
}
void (*o_ro_max_i)(void*, int32_t, const void*) = nullptr;
void h_ro_max_i(void* self, int32_t v, const void* mi) {
    int mx = read_room_limit();
    if (mx >= 0 && v != mx) { logf_("лимит игроков: игра ставила %d, ставлю %d", v, mx); v = mx; }
    if (o_ro_max_i) o_ro_max_i(self, v, mi);
}
bool hook_max_setter(const char* cls) {
    void* k = bearite_find_class("Photon.Realtime", cls);
    void* m = k ? bearite_il2.class_get_method_from_name(k, "set_MaxPlayers", 1) : nullptr;
    if (!m) { logf_("лимит: у %s нет set_MaxPlayers (поле или другой класс)", cls); return false; }
    auto type_name = sym<const char* (*)(void*)>("il2cpp_type_get_name");
    void* pt = method_param ? method_param(m, 0) : nullptr;
    std::string tn = pt && type_name ? type_name(pt) : "";
    void* code = bearite_method_code(m);
    if (!code) return false;
    bool isByte = tn == "System.Byte" || tn == "System.SByte";
    int rc = isByte ? A->hook(code, (void*)h_ro_max_b, (void**)&o_ro_max_b) : A->hook(code, (void*)h_ro_max_i, (void**)&o_ro_max_i);
    logf_("лимит: перехват %s.set_MaxPlayers(%s): %s", cls, tn.c_str(), rc == 0 ? "готово" : "не удался");
    return rc == 0;
}

uint8_t (*o_create_room)(void*, void*, void*, void*, const void*) = nullptr;
uint8_t h_create_room(void* name, void* opts, void* lobby, void* friends, const void* mi) {
    try { set_room_max(opts); } catch (...) {}
    return o_create_room ? o_create_room(name, opts, lobby, friends, mi) : 0;
}
uint8_t (*o_join_create_room)(void*, void*, void*, void*, const void*) = nullptr;
uint8_t h_join_create_room(void* name, void* opts, void* lobby, void* friends, const void* mi) {
    try { set_room_max(opts); } catch (...) {}
    return o_join_create_room ? o_join_create_room(name, opts, lobby, friends, mi) : 0;
}

// ---------------------------------------------------------------- реплей по мотивам Replay Mod
// Запись: каждые 100 мс позиция и поворот всех игроков комнаты (в одиночной игре — только твоя). Просмотр: призраки-капсулы,
// пауза, перемотка, скорость, свободная камера и путь камеры по ключевым кадрам. Записи лежат в maps/replays/<имя>.rpl,
// ключевые кадры — рядом в <имя>.cam. Команды лаунчера (maps/_cmd): «rp\tstart|stop|save\tимя|load\tимя|play|stopplay|pause|resume|
// seek\tмс|speed\tx|cam\t0/1/2|keys\tимя». Свободная камера читает позу из maps/_rpcam («x y z yaw pitch»), состояние
// пишется в maps/_replay.
struct RpEnt { int id; float p[3]; float yaw; };
struct RpFrame { long long t; std::vector<RpEnt> e; };
struct RpPl { int id; std::string nick; float p[3]; float yaw; };
struct RpKey { long long t; float p[3]; float yaw, pitch; };

std::vector<RpFrame> g_rpFrames;
std::map<int, std::string> g_rpNicks;
std::string g_rpScene, g_rpMsg, g_rpStatus = "?";
bool g_rpRec = false, g_rpSess = false, g_rpPaused = false, g_rpCamHeld = false;
long long g_rpRecStart = 0, g_rpLast = 0, g_rpPrevNow = 0, g_rpStatusAt = 0, g_rpStatusWrite = 0, g_rpFreeStamp = 0;
double g_rpT = 0, g_rpSpeed = 1.0;
int g_rpCamMode = 0;  // 0 камера игры, 1 свободная, 2 по ключевым кадрам
std::map<int, uintptr_t> g_rpGhosts;
std::vector<RpKey> g_rpKeys;
std::vector<uintptr_t> g_rpCamCtl;
float g_rpFree[5] = {0, 0, 0, 0, 0};
void* g_rpSetEn = nullptr;
const size_t RP_MAX_FRAMES = 36000;  // час записи

long long rp_dur() { return g_rpFrames.empty() ? 0 : g_rpFrames.back().t; }

/** Имя файла записи: без путей и точек, чтобы нельзя было выйти из папки replays. */
std::string rp_path(const std::string& name, const char* ext) {
    std::string o;
    for (char c : name) o += (c == '/' || c == '\\' || c == '.' || c == ':' || (unsigned char)c < 32) ? '_' : c;
    if (o.empty() || o.size() > 120) o = "replay";
    return g_mapsDir + "/replays/" + o + ext;
}

float rp_yaw_of(void* tr) {
    if (!tr || !F.get_forward) return 0.f;
    void* fv = inv(F.get_forward, tr);
    if (!fv) return 0.f;
    const float* f = (const float*)obj_unbox(fv);
    return atan2f(f[0], f[2]) * 57.29578f;
}

/** Все игроки комнаты: позиция, поворот, номер и ник Photon (как в publish_positions). В одиночной игре — свой медведь. */
void rp_collect(long long now, std::vector<RpPl>& out) {
    static void *npcT = nullptr, *pvT = nullptr, *pvK = nullptr, *getOwner = nullptr;
    if (!npcT) {
        npcT = type_of("", "NetworkPlayerController");
        pvT = type_of("Photon.Pun", "PhotonView");
        pvK = bearite_find_class("Photon.Pun", "PhotonView");
        getOwner = pvK ? bearite_il2.class_get_method_from_name(pvK, "get_Owner", 0) : nullptr;
    }
    if (npcT && F.get_transform && F.get_position) {
        void* arr = find_objects(npcT);
        uintptr_t n = arr ? arr_len(arr) : 0;
        for (uintptr_t i = 0; i < n && i < 64; ++i) {
            void* c = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!c) continue;
            void* tr = inv(F.get_transform, c);
            void* pv = tr ? inv(F.get_position, tr) : nullptr;
            if (!pv) continue;
            RpPl p;
            p.id = -(int)(i + 1);
            memcpy(p.p, obj_unbox(pv), sizeof p.p);
            p.yaw = rp_yaw_of(tr);
            void* go = F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
            if (go && pvT && getOwner && F.get_component) {
                void* a[1] = {pvT};
                if (void* view = inv(F.get_component, go, a)) if (void* owner = inv(getOwner, view)) {
                    void* pk = obj_class(owner);
                    void* gA = bearite_il2.class_get_method_from_name(pk, "get_ActorNumber", 0);
                    void* gN = bearite_il2.class_get_method_from_name(pk, "get_NickName", 0);
                    if (gA) if (void* r = inv(gA, owner)) p.id = *(const int*)obj_unbox(r);
                    if (gN) p.nick = utf8(inv(gN, owner));
                }
            }
            for (auto& ch : p.nick) if (ch == '\t' || ch == '\n' || ch == '\r' || ch == ',' || ch == ';') ch = ' ';
            out.push_back(p);
        }
    }
    if (out.empty() && F.get_position) if (void* tr = pick_player(now)) if (void* pv = inv(F.get_position, tr)) {
        RpPl p;
        p.id = 0;
        p.nick = "Ты";
        memcpy(p.p, obj_unbox(pv), sizeof p.p);
        p.yaw = rp_yaw_of(tr);
        out.push_back(p);
    }
}

// ---- призраки

void rp_ghost_kill(uintptr_t h, bool destroy) {
    if (!h) return;
    if (destroy) if (void* go = target(h)) if (F.destroy) { void* a[1] = {go}; inv(F.destroy, nullptr, a); }
    gch_free(h);
}

void rp_ghosts_clear(bool destroy) {
    for (auto& kv : g_rpGhosts) rp_ghost_kill(kv.second, destroy);
    g_rpGhosts.clear();
}

uintptr_t rp_make_ghost(int id) {
    if (!F.create_primitive) return 0;
    int t = 1;  // PrimitiveType.Capsule
    void* a[1] = {&t};
    bool ok = false;
    void* go = inv(F.create_primitive, nullptr, a, &ok);
    if (!go) return 0;
    uintptr_t h = gch_new(go, 0);
    if (F.type_collider && F.get_component && F.collider_enabled) {  // призрак ни за что не цепляется
        void* b[1] = {F.type_collider};
        void* col = inv(F.get_component, go, b);
        if (col) { uint8_t off = 0; void* c[1] = {&off}; inv(F.collider_enabled, col, c); }
    }
    if (F.set_name) { std::string nm = "Bearite/replay " + std::to_string(id); void* b[1] = {bearite_il2.string_new(nm.c_str())}; inv(F.set_name, go, b); }
    static const Col pal[] = {{0.35f, 0.8f, 1.f, 1.f}, {1.f, 0.6f, 0.3f, 1.f}, {0.6f, 1.f, 0.5f, 1.f}, {1.f, 0.5f, 0.8f, 1.f}, {0.9f, 0.85f, 0.3f, 1.f}, {0.7f, 0.6f, 1.f, 1.f}};
    if (F.type_renderer && F.get_component && F.get_material && F.set_color) {
        void* b[1] = {F.type_renderer};
        void* rend = inv(F.get_component, go, b);
        void* mat = rend ? inv(F.get_material, rend) : nullptr;
        if (mat) { Col c = pal[((id % 6) + 6) % 6]; void* d[1] = {&c}; inv(F.set_color, mat, d); }
    }
    if (F.go_transform && F.set_scale) {
        void* tr = inv(F.go_transform, go);
        if (tr) { float v[3] = {0.8f, 0.8f, 0.8f}; void* d[1] = {v}; inv(F.set_scale, tr, d); }
    }
    return h;
}

/** Ставит призраков в положение момента T (линейная интерполяция между кадрами записи). */
void rp_sample(double T) {
    if (g_rpFrames.size() < 2) return;
    size_t lo = 0, hi = g_rpFrames.size() - 1;
    while (lo < hi) {  // последний кадр с t <= T
        size_t mid = (lo + hi + 1) / 2;
        if ((double)g_rpFrames[mid].t <= T) lo = mid; else hi = mid - 1;
    }
    const RpFrame& a = g_rpFrames[lo];
    const RpFrame& b = g_rpFrames[std::min(lo + 1, g_rpFrames.size() - 1)];
    double span = (double)(b.t - a.t);
    float k = span > 0 ? (float)std::min(1.0, std::max(0.0, (T - (double)a.t) / span)) : 0.f;
    std::unordered_set<int> seen;
    for (const auto& e0 : a.e) {
        const RpEnt* e1 = nullptr;
        for (const auto& x : b.e) if (x.id == e0.id) { e1 = &x; break; }
        float p[3];
        float yaw = e0.yaw;
        for (int j = 0; j < 3; ++j) p[j] = e1 ? e0.p[j] + (e1->p[j] - e0.p[j]) * k : e0.p[j];
        if (e1) {
            float d = e1->yaw - e0.yaw;
            while (d > 180.f) d -= 360.f;
            while (d < -180.f) d += 360.f;
            yaw = e0.yaw + d * k;
        }
        seen.insert(e0.id);
        auto it = g_rpGhosts.find(e0.id);
        void* go = it != g_rpGhosts.end() ? target(it->second) : nullptr;
        if (!go) {
            if (it != g_rpGhosts.end()) { rp_ghost_kill(it->second, false); g_rpGhosts.erase(it); }
            uintptr_t h = rp_make_ghost(e0.id);
            if (!h) continue;
            g_rpGhosts[e0.id] = h;
            go = target(h);
        }
        void* tr = go && F.go_transform ? inv(F.go_transform, go) : nullptr;
        if (!tr) continue;
        V3 pos{p[0], p[1] + 0.8f, p[2]};  // капсула с центром посередине: ставим её на землю
        void* pa[1] = {&pos};
        inv(F.set_position, tr, pa);
        V3 eu{0.f, yaw, 0.f};
        void* ea[1] = {&eu};
        inv(F.set_euler, tr, ea);
    }
    for (auto it = g_rpGhosts.begin(); it != g_rpGhosts.end();) {  // тех, кого нет в этом кадре, убираем
        if (!seen.count(it->first)) { rp_ghost_kill(it->second, true); it = g_rpGhosts.erase(it); } else ++it;
    }
}

// ---- камера

void* rp_en_method() {
    if (!g_rpSetEn) {
        void* k = bearite_find_class("UnityEngine", "Behaviour");
        g_rpSetEn = k ? bearite_il2.class_get_method_from_name(k, "set_enabled", 1) : nullptr;
    }
    return g_rpSetEn;
}

/** Отключает родной контроллер камеры игры, чтобы он не перебивал нашу позу. */
void rp_cam_hold() {
    if (g_rpCamHeld) return;
    g_rpCamHeld = true;
    void* setEn = rp_en_method();
    void* ct = type_of("", "CameraController");
    int n = 0;
    if (setEn && ct) if (void* arr = find_objects(ct)) {
        uintptr_t cnt = arr_len(arr);
        for (uintptr_t i = 0; i < cnt && i < 8; ++i) {
            void* o = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!o) continue;
            uint8_t off = 0;
            void* a[1] = {&off};
            inv(setEn, o, a);
            g_rpCamCtl.push_back(gch_new(o, 0));
            ++n;
        }
    }
    logf_("реплей: родная камера отключена у %d контроллеров (CameraController=%d, set_enabled=%d)", n, ct != nullptr, setEn != nullptr);
}

void rp_cam_release(bool alive) {
    if (!g_rpCamHeld) return;
    g_rpCamHeld = false;
    void* setEn = rp_en_method();
    for (uintptr_t h : g_rpCamCtl) {
        if (alive && setEn) if (void* o = target(h)) { uint8_t on = 1; void* a[1] = {&on}; inv(setEn, o, a); }
        gch_free(h);
    }
    g_rpCamCtl.clear();
    logf_("реплей: родная камера возвращена");
}

/** Поза главной камеры: x y z, поворот вокруг Y и наклон (в градусах, вниз — плюс, как в Unity). */
bool rp_cam_pose(float* st) {
    void* cam = F.cam_main ? inv(F.cam_main, nullptr) : nullptr;
    void* tr = cam && F.get_transform ? inv(F.get_transform, cam) : nullptr;
    void* pv = tr && F.get_position ? inv(F.get_position, tr) : nullptr;
    void* fv = tr && F.get_forward ? inv(F.get_forward, tr) : nullptr;
    if (!pv || !fv) return false;
    memcpy(st, obj_unbox(pv), 3 * sizeof(float));
    const float* f = (const float*)obj_unbox(fv);
    st[3] = atan2f(f[0], f[2]) * 57.29578f;
    float y = std::max(-1.f, std::min(1.f, f[1]));
    st[4] = -asinf(y) * 57.29578f;
    return true;
}

void rp_key_pose(double T, float* st) {
    const auto& K = g_rpKeys;
    const RpKey* one = T <= (double)K.front().t ? &K.front() : (T >= (double)K.back().t ? &K.back() : nullptr);
    if (one) { memcpy(st, one->p, 3 * sizeof(float)); st[3] = one->yaw; st[4] = one->pitch; return; }
    size_t i = 0;
    while (i + 1 < K.size() && (double)K[i + 1].t <= T) ++i;
    const RpKey& a = K[i];
    const RpKey& b = K[i + 1];
    double u = (T - (double)a.t) / (double)(b.t - a.t);
    u = u * u * (3.0 - 2.0 * u);  // плавный старт и остановка на каждом ключе
    for (int j = 0; j < 3; ++j) st[j] = a.p[j] + (float)((b.p[j] - a.p[j]) * u);
    float dy = b.yaw - a.yaw;
    while (dy > 180.f) dy -= 360.f;
    while (dy < -180.f) dy += 360.f;
    st[3] = a.yaw + (float)(dy * u);
    st[4] = a.pitch + (float)((b.pitch - a.pitch) * u);
}

long long rp_free_stamp() {
    struct stat sb;
    if (stat((g_mapsDir + "/_rpcam").c_str(), &sb) != 0) return 0;
    return (long long)sb.st_mtim.tv_sec * 1000000000LL + sb.st_mtim.tv_nsec;
}

void rp_cam_apply() {
    float st[5];
    bool have = false;
    if (g_rpCamMode == 1) {
        long long stamp = rp_free_stamp();
        if (stamp != g_rpFreeStamp) {  // лаунчер переписал позу свободной камеры
            g_rpFreeStamp = stamp;
            if (FILE* f = fopen((g_mapsDir + "/_rpcam").c_str(), "r")) {
                float v[5];
                if (fscanf(f, "%f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5) memcpy(g_rpFree, v, sizeof v);
                fclose(f);
            }
        }
        memcpy(st, g_rpFree, sizeof st);
        have = true;
    } else if (g_rpCamMode == 2 && g_rpKeys.size() >= 2) {
        rp_key_pose(g_rpT, st);
        have = true;
    }
    if (!have) { rp_cam_release(true); return; }
    rp_cam_hold();
    void* cam = F.cam_main ? inv(F.cam_main, nullptr) : nullptr;
    void* tr = cam && F.get_transform ? inv(F.get_transform, cam) : nullptr;
    if (!tr || !F.set_position || !F.set_euler) return;
    V3 pos{st[0], st[1], st[2]};
    void* a[1] = {&pos};
    inv(F.set_position, tr, a);
    V3 eu{st[4], st[3], 0.f};
    void* b[1] = {&eu};
    inv(F.set_euler, tr, b);
}

/** Камера редактора карт: пока лаунчер обновляет maps/_edcam (x y z yaw pitch fov), настоящая камера игры смотрит оттуда,
 *  а родной контроллер камеры выключен. Нет свежего файла — камера возвращается игре. */
bool g_edCam = false;
void* g_edFovSet = nullptr;
float g_edOldFov = 60.f;
float g_edPose[6] = {0, 0, 0, 0, 0, 60.f};
long long g_edStamp = 0;

// Меню паузы и весь интерфейс игры (Canvas) на время редактора скрываем: в окне карты должен быть только мир
std::vector<uintptr_t> g_edCanvas;
long long g_edCanvasScan = 0;

void ed_ui_scan() {
    static void *cvK = nullptr, *getEn = nullptr; static bool init = false;
    if (!init) {
        init = true;
        cvK = bearite_find_class("UnityEngine", "Canvas");
        void* bk = bearite_find_class("UnityEngine", "Behaviour");
        getEn = bk ? bearite_il2.class_get_method_from_name(bk, "get_enabled", 0) : nullptr;
    }
    void* setEn = rp_en_method();
    if (!cvK || !getEn || !setEn) return;
    void* arr = find_objects(cvK);
    if (!arr) return;
    uintptr_t cnt = arr_len(arr);
    int added = 0;
    for (uintptr_t i = 0; i < cnt && i < 64; ++i) {
        void* o = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!o) continue;
        void* en = inv(getEn, o);
        if (!en || !*(const uint8_t*)obj_unbox(en)) continue;
        uint8_t off = 0; void* a[1] = {&off}; inv(setEn, o, a);
        g_edCanvas.push_back(gch_new(o, 0)); ++added;
    }
    if (added) logf_("камера редактора: скрыто окон интерфейса игры: %d", added);
}

void ed_ui_restore() {
    void* setEn = rp_en_method();
    for (uintptr_t h : g_edCanvas) {
        if (setEn) if (void* o = target(h)) { uint8_t on = 1; void* a[1] = {&on}; inv(setEn, o, a); }
        gch_free(h);
    }
    g_edCanvas.clear();
}

void ed_cam_tick() {
    if (g_rpCamMode != 0) return;   // идёт реплей со своей камерой
    struct stat sb;
    bool fresh = false;
    if (stat((g_mapsDir + "/_edcam").c_str(), &sb) == 0) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        double age = (double)(ts.tv_sec - sb.st_mtim.tv_sec) + (double)(ts.tv_nsec - sb.st_mtim.tv_nsec) / 1e9;
        fresh = age < 1.5;
        long long stamp = (long long)sb.st_mtim.tv_sec * 1000000000LL + sb.st_mtim.tv_nsec;
        if (fresh && stamp != g_edStamp) {
            g_edStamp = stamp;
            if (FILE* f = fopen((g_mapsDir + "/_edcam").c_str(), "r")) {
                float v[6];
                if (fscanf(f, "%f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) memcpy(g_edPose, v, sizeof v);
                fclose(f);
            }
        }
    }
    if (!fresh) {
        if (g_edCam) {
            g_edCam = false; rp_cam_release(true); ed_ui_restore();
            void* cm = F.cam_main ? inv(F.cam_main, nullptr) : nullptr;
            if (g_edFovSet && cm) { float fv = g_edOldFov; void* a[1] = {&fv}; inv(g_edFovSet, cm, a); }
            logf_("камера редактора: возвращена игре");
        }
        return;
    }
    static void *camK, *setFov, *getFov; static bool init = false; static float oldFov = 60.f;
    if (!init) {
        init = true;
        camK = bearite_find_class("UnityEngine", "Camera");
        setFov = camK ? bearite_il2.class_get_method_from_name(camK, "set_fieldOfView", 1) : nullptr;
        getFov = camK ? bearite_il2.class_get_method_from_name(camK, "get_fieldOfView", 0) : nullptr;
    }
    void* cam = F.cam_main ? inv(F.cam_main, nullptr) : nullptr;
    void* tr = cam && F.get_transform ? inv(F.get_transform, cam) : nullptr;
    if (!tr || !F.set_position || !F.set_euler) return;
    if (!g_edCam) {
        g_edCam = true;
        rp_cam_hold();
        if (getFov) if (void* fv = inv(getFov, cam)) g_edOldFov = *(const float*)obj_unbox(fv);
        g_edFovSet = setFov;
        logf_("камера редактора: взята у игры");
    }
    { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); long long ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
      if (ms - g_edCanvasScan > 400) { g_edCanvasScan = ms; ed_ui_scan(); } }
    V3 pos{g_edPose[0], g_edPose[1], g_edPose[2]};
    { void* a[1] = {&pos}; inv(F.set_position, tr, a); }
    V3 eu{g_edPose[4], g_edPose[3], 0.f};
    { void* a[1] = {&eu}; inv(F.set_euler, tr, a); }
    if (setFov) { float fov = g_edPose[5]; void* a[1] = {&fov}; inv(setFov, cam, a); }
}

// ---- сеанс просмотра, файлы, команды

void rp_end_session(bool alive) {
    rp_ghosts_clear(alive);
    rp_cam_release(alive);
    g_rpSess = false;
    g_rpPaused = false;
    g_rpCamMode = 0;
}

void rp_begin_session() {
    if (g_rpFrames.size() < 2) { g_rpMsg = "Записи нет"; return; }
    if (!g_rpScene.empty() && g_rpScene != g_scene) { g_rpMsg = "Запись сделана в сцене «" + g_rpScene + "», сейчас «" + g_scene + "»: открой ту же карту"; return; }
    g_rpRec = false;
    g_rpSess = true;
    g_rpPaused = false;
    g_rpT = 0;
    g_rpPrevNow = 0;
    g_rpMsg.clear();
}

bool rp_save(const std::string& name) {
    if (g_rpFrames.empty()) return false;
    mkdir((g_mapsDir + "/replays").c_str(), 0775);
    FILE* f = fopen(rp_path(name, ".rpl").c_str(), "w");
    if (!f) return false;
    fprintf(f, "BRP1\t%s\t%d\t%lld\n", g_rpScene.c_str(), (int)g_rpFrames.size(), rp_dur());
    for (auto& kv : g_rpNicks) fprintf(f, "N\t%d\t%s\n", kv.first, kv.second.c_str());
    for (auto& fr : g_rpFrames) {
        fprintf(f, "F\t%lld", fr.t);
        for (auto& e : fr.e) fprintf(f, "\t%d,%.2f,%.2f,%.2f,%.1f", e.id, e.p[0], e.p[1], e.p[2], e.yaw);
        fputc('\n', f);
    }
    fclose(f);
    return true;
}

bool rp_load(const std::string& name) {
    FILE* f = fopen(rp_path(name, ".rpl").c_str(), "r");
    if (!f) return false;
    std::string text, chunk(65536, '\0');
    size_t n;
    while ((n = fread(&chunk[0], 1, chunk.size(), f)) > 0) text.append(chunk.data(), n);
    fclose(f);
    std::vector<RpFrame> frames;
    std::map<int, std::string> nicks;
    std::string scene;
    bool head = false;
    size_t st = 0;
    while (st < text.size()) {
        size_t e = text.find('\n', st);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(st, e - st);
        st = e + 1;
        if (line.empty()) continue;
        auto p = split_tab(line);
        if (p.empty()) continue;
        if (!head) {
            if (p[0] != "BRP1") return false;
            head = true;
            if (p.size() > 1) scene = p[1];
            continue;
        }
        if (p[0] == "N" && p.size() >= 3) nicks[atoi(p[1].c_str())] = p[2];
        else if (p[0] == "F" && p.size() >= 2) {
            RpFrame fr;
            fr.t = atoll(p[1].c_str());
            for (size_t i = 2; i < p.size(); ++i) {
                int id;
                float x, y, z, yw;
                if (sscanf(p[i].c_str(), "%d,%f,%f,%f,%f", &id, &x, &y, &z, &yw) != 5) continue;
                RpEnt en;
                en.id = id; en.p[0] = x; en.p[1] = y; en.p[2] = z; en.yaw = yw;
                fr.e.push_back(en);
            }
            frames.push_back(std::move(fr));
        }
    }
    if (frames.size() < 2) return false;
    g_rpFrames.swap(frames);
    g_rpNicks.swap(nicks);
    g_rpScene = scene;
    return true;
}

void rp_load_keys(const std::string& name) {
    g_rpKeys.clear();
    FILE* f = fopen(rp_path(name, ".cam").c_str(), "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        long long t;
        float x, y, z, yw, pt;
        if (sscanf(line, "%lld %f %f %f %f %f", &t, &x, &y, &z, &yw, &pt) != 6) continue;
        RpKey k;
        k.t = t; k.p[0] = x; k.p[1] = y; k.p[2] = z; k.yaw = yw; k.pitch = pt;
        g_rpKeys.push_back(k);
    }
    fclose(f);
    std::sort(g_rpKeys.begin(), g_rpKeys.end(), [](const RpKey& a, const RpKey& b) { return a.t < b.t; });
    std::vector<RpKey> u;  // два ключа в один момент не нужны
    for (auto& k : g_rpKeys) if (u.empty() || k.t > u.back().t) u.push_back(k);
    g_rpKeys.swap(u);
}

/** Сцена сменилась: объекты Unity уничтожил сам; запись остаётся в памяти, чтобы её можно было сохранить. */
void rp_reset() {
    bool was = g_rpSess || g_rpRec;
    g_rpRec = false;
    rp_end_session(false);
    if (was) g_rpMsg = "Сцена сменилась: запись и просмотр остановлены";
}

void rp_command(const std::vector<std::string>& p) {
    if (p.size() < 2) return;
    const std::string& w = p[1];
    std::string a2 = p.size() > 2 ? p[2] : "";
    long long now = now_ms();
    if (w == "start") {
        if (g_rpSess) rp_end_session(true);
        g_rpFrames.clear(); g_rpNicks.clear();
        g_rpScene = g_scene; g_rpRec = true; g_rpRecStart = now; g_rpLast = 0; g_rpMsg.clear();
        logf_("реплей: запись началась в сцене «%s»", g_scene.c_str());
    } else if (w == "stop") {
        g_rpRec = false;
        logf_("реплей: запись остановлена, кадров %d", (int)g_rpFrames.size());
    } else if (w == "save") {
        g_rpMsg = rp_save(a2) ? "Запись сохранена" : "Не удалось сохранить запись";
    } else if (w == "load") {
        if (g_rpSess) rp_end_session(true);
        g_rpRec = false;
        if (rp_load(a2)) { g_rpMsg.clear(); rp_load_keys(a2); logf_("реплей: загружено «%s», кадров %d", a2.c_str(), (int)g_rpFrames.size()); }
        else g_rpMsg = "Не удалось открыть запись";
    } else if (w == "play") {
        rp_begin_session();
    } else if (w == "stopplay") {
        rp_end_session(true);
    } else if (w == "pause") {
        g_rpPaused = true;
    } else if (w == "resume") {
        if (g_rpSess && g_rpT >= (double)rp_dur()) g_rpT = 0;  // повтор после конца: сначала
        g_rpPaused = false;
        g_rpPrevNow = 0;
    } else if (w == "seek") {
        g_rpT = std::max(0.0, std::min((double)rp_dur(), atof(a2.c_str())));
    } else if (w == "speed") {
        g_rpSpeed = std::max(0.1, std::min(8.0, atof(a2.c_str())));
    } else if (w == "cam") {
        int m = atoi(a2.c_str());
        if (!g_rpSess) return;
        if (m == 1) {  // свободная камера стартует с текущей позы
            float st[5];
            if (rp_cam_pose(st)) memcpy(g_rpFree, st, sizeof st);
            g_rpFreeStamp = rp_free_stamp();
        }
        g_rpCamMode = (m == 1 || m == 2) ? m : 0;
    } else if (w == "keys") {
        rp_load_keys(a2);
    }
}

void rp_write_status(long long now) {
    if (now - g_rpStatusAt < (g_rpSess ? 100 : 300)) return;
    g_rpStatusAt = now;
    float cp[5] = {0, 0, 0, 0, 0};
    if (g_rpSess) rp_cam_pose(cp);
    char buf[700];
    snprintf(buf, sizeof buf, "%d\t%d\t%d\t%d\t%lld\t%lld\t%.2f\t%d\t%d\t%.2f\t%.2f\t%.2f\t%.1f\t%.1f\t%s\t%s\n",
             g_rpRec ? 1 : 0, g_rpSess ? 1 : 0, g_rpPaused ? 1 : 0, (int)g_rpFrames.size(), rp_dur(), (long long)g_rpT, g_rpSpeed,
             g_rpCamMode, (int)g_rpKeys.size(), cp[0], cp[1], cp[2], cp[3], cp[4], g_rpScene.c_str(), g_rpMsg.c_str());
    if (g_rpStatus == buf && now - g_rpStatusWrite < 4000) return;  // без изменений всё равно обновляем время файла: так видно, что игра жива
    g_rpStatus = buf;
    g_rpStatusWrite = now;
    std::string path = g_mapsDir + "/_replay", tmp = g_mapsDir + "/.replay.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) { fputs(buf, f); fclose(f); rename(tmp.c_str(), path.c_str()); }
}

void replay_tick(long long now) {
    if (g_rpRec && now - g_rpLast >= 100) {  // 10 кадров в секунду
        g_rpLast = now;
        if (g_rpFrames.size() >= RP_MAX_FRAMES) { g_rpRec = false; g_rpMsg = "Запись остановлена: лимит в час"; }
        else {
            std::vector<RpPl> pl;
            rp_collect(now, pl);
            RpFrame fr;
            fr.t = now - g_rpRecStart;
            for (auto& q : pl) {
                RpEnt e;
                e.id = q.id; memcpy(e.p, q.p, sizeof e.p); e.yaw = q.yaw;
                fr.e.push_back(e);
                if (!g_rpNicks.count(q.id)) g_rpNicks[q.id] = q.nick;
            }
            g_rpFrames.push_back(std::move(fr));
        }
    }
    if (g_rpSess) {
        if (g_rpPrevNow == 0) g_rpPrevNow = now;
        if (!g_rpPaused) {
            g_rpT += (double)(now - g_rpPrevNow) * g_rpSpeed;
            if (g_rpT >= (double)rp_dur()) { g_rpT = (double)rp_dur(); g_rpPaused = true; }
        }
        g_rpPrevNow = now;
        rp_sample(g_rpT);
        rp_cam_apply();
    }
    rp_write_status(now);
}

// ------------------------------------------------- копия родной кнопки «Достижения» в меню паузы
// Клонируем настоящую кнопку игры (объект Unity целиком: спрайты, шрифт, обводка), ставим над оригиналом,
// меняем надпись на «Меню» и отключаем компонент Button. Нажатие ловит прозрачная область лаунчера (maps/_menubtn).
bool g_pmOpen = false;
long long g_pmOpenAt = 0, g_pmLast = 0;
int g_pmMiss = 0;
int g_pmTries = 0;

struct PmBtn { void* go = nullptr; void* tr = nullptr; float p[3] = {0, 0, 0}; std::string text, name; };

void pm_status(const std::string& s) {
    std::string path = g_mapsDir + "/_menubtn", tmp = g_mapsDir + "/.menubtn.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) { fputs(s.c_str(), f); fclose(f); rename(tmp.c_str(), path.c_str()); }
}

struct PmTypes {
    bool init = false;
    void *tButton = nullptr, *tText = nullptr, *tTmp = nullptr;
    void *cText = nullptr, *cTmp = nullptr;
    void *getText = nullptr, *setText = nullptr, *getTmp = nullptr, *setTmp = nullptr;
    void *sibGet = nullptr, *sibSet = nullptr;
} PM;

void pm_init() {
    if (PM.init) return;
    PM.init = true;
    PM.tButton = type_of("UnityEngine.UI", "Button");
    PM.tText = type_of("UnityEngine.UI", "Text");
    PM.tTmp = type_of("TMPro", "TMP_Text");
    PM.cText = bearite_find_class("UnityEngine.UI", "Text");
    PM.cTmp = bearite_find_class("TMPro", "TMP_Text");
    PM.getText = PM.cText ? bearite_il2.class_get_method_from_name(PM.cText, "get_text", 0) : nullptr;
    PM.getTmp = PM.cTmp ? bearite_il2.class_get_method_from_name(PM.cTmp, "get_text", 0) : nullptr;
    PM.setText = PM.cText ? find_method_types(PM.cText, "set_text", {"String"}) : nullptr;
    PM.setTmp = PM.cTmp ? find_method_types(PM.cTmp, "set_text", {"String"}) : nullptr;
    if (void* trk = bearite_find_class("UnityEngine", "Transform")) {
        PM.sibGet = bearite_il2.class_get_method_from_name(trk, "GetSiblingIndex", 0);
        PM.sibSet = bearite_il2.class_get_method_from_name(trk, "SetSiblingIndex", 1);
    }
    logf_("кнопка меню паузы: Button=%d Text=%d TMP=%d sibling=%d", PM.tButton != nullptr, PM.tText != nullptr, PM.tTmp != nullptr, PM.sibSet != nullptr);
}

/** Текст первой надписи (Text или TextMeshPro) внутри кнопки. */
std::string pm_get_text(void* go) {
    if (!F.get_comps_children) return "";
    for (int kind = 0; kind < 2; ++kind) {
        void* t = kind == 0 ? PM.tText : PM.tTmp;
        void* m = kind == 0 ? PM.getText : PM.getTmp;
        if (!t || !m) continue;
        bool inc = true;
        void* a[2] = {t, &inc};
        void* arr = inv(F.get_comps_children, go, a);
        if (!arr || arr_len(arr) == 0) continue;
        void* c = *(void**)arr_elem(arr, sizeof(void*), 0);
        if (!c) continue;
        std::string r = utf8(inv(m, c));
        if (!r.empty()) return r;
    }
    return "";
}

void pm_set_text(void* go, const char* text) {
    if (!F.get_comps_children) return;
    for (int kind = 0; kind < 2; ++kind) {
        void* t = kind == 0 ? PM.tText : PM.tTmp;
        void* m = kind == 0 ? PM.setText : PM.setTmp;
        if (!t || !m) continue;
        bool inc = true;
        void* a[2] = {t, &inc};
        void* arr = inv(F.get_comps_children, go, a);
        if (!arr) continue;
        uintptr_t n = arr_len(arr);
        for (uintptr_t i = 0; i < n && i < 8; ++i) {
            void* c = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!c) continue;
            void* b[1] = {bearite_il2.string_new(text)};
            inv(m, c, b);
        }
    }
}

void pm_scan(std::vector<PmBtn>& out) {
    void* arr = find_objects(PM.tButton);
    if (!arr) return;
    uintptr_t n = arr_len(arr);
    for (uintptr_t i = 0; i < n && i < 300; ++i) {
        void* c = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!c) continue;
        PmBtn b;
        b.go = F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
        b.tr = inv(F.get_transform, c);
        if (!b.go || !b.tr) continue;
        if (void* pv = inv(F.get_position, b.tr)) memcpy(b.p, obj_unbox(pv), sizeof b.p);
        b.name = name_of(b.go);
        b.text = pm_get_text(b.go);
        out.push_back(b);
    }
}

/** «Оцените игру!» и аналоги: кнопка из паузы вырезается. */
bool pm_is_rate(const std::string& t) {
    for (const char* k : {"ценит", "ЦЕНИТ", "Rate", "RATE", "Bewert", "valu", "Califi", "Avali", "Noter", "Valuta"})
        if (t.find(k) != std::string::npos) return true;
    return false;
}

bool pm_is_achievements(const std::string& t) {
    for (const char* k : {"остижен", "ОСТИЖЕН", "chievem", "CHIEVEM", "ogros", "ccès", "rfolg"})
        if (t.find(k) != std::string::npos) return true;
    return false;
}

void (*o_btn_click)(void*, void*, const void*) = nullptr;
void (*o_btn_submit)(void*, void*, const void*) = nullptr;
int g_pmClicks = 0;

/** Нажата ли наша копия кнопки. Нажатие не отдаём игре (иначе откроются «Достижения»), а сообщаем лаунчеру. */
bool pm_is_ours(void* btn) {
    if (!btn || !F.get_gameobject) return false;
    void* go = inv(F.get_gameobject, btn);
    return go && name_of(go) == "BeariteMenuButton";
}
void pm_clicked() {
    ++g_pmClicks;
    std::string path = g_mapsDir + "/_menuclick", tmp = g_mapsDir + "/.menuclick.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) { fprintf(f, "%d", g_pmClicks); fclose(f); rename(tmp.c_str(), path.c_str()); }
    logf_("нажата кнопка «Меню» в паузе");
}
int g_achClicks = 0;
/** Кнопка «Достижения» в паузе: вместо окна Google Play открываем своё (лаунчер следит за maps/_achclick). */
bool pm_is_ach_button(void* btn) {
    if (!btn || !F.get_gameobject) return false;
    void* go = inv(F.get_gameobject, btn);
    if (!go || name_of(go) == "BeariteMenuButton") return false;
    return pm_is_achievements(pm_get_text(go));
}
void pm_ach_clicked() {
    ++g_achClicks;
    std::string path = g_mapsDir + "/_achclick", tmp = g_mapsDir + "/.achclick.tmp";
    if (FILE* f = fopen(tmp.c_str(), "w")) { fprintf(f, "%d", g_achClicks); fclose(f); rename(tmp.c_str(), path.c_str()); }
    logf_("нажата кнопка «Достижения» в паузе");
}
void h_btn_click(void* self, void* ev, const void* mi) {
    if (pm_is_ours(self)) { pm_clicked(); return; }
    if (pm_is_ach_button(self)) { pm_ach_clicked(); return; }
    if (o_btn_click) o_btn_click(self, ev, mi);
}
void h_btn_submit(void* self, void* ev, const void* mi) {
    if (pm_is_ours(self)) { pm_clicked(); return; }
    if (pm_is_ach_button(self)) { pm_ach_clicked(); return; }
    if (o_btn_submit) o_btn_submit(self, ev, mi);
}

/** Иконка копии кнопки «Меню»: вместо джойстика — пазл (картинку кладёт лаунчер в maps/textures/_puzzle.tex). */
void pm_set_icon(void* clone) {
    static bool failedOnce = false;
    void* tImg = type_of("UnityEngine.UI", "Image");
    void* imgK = bearite_find_class("UnityEngine.UI", "Image");
    void* spK = bearite_find_class("UnityEngine", "Sprite");
    if (!tImg || !imgK || !spK || !F.get_comps_children) { if (!failedOnce) logf_("иконка кнопки: нет Image/Sprite"); failedOnce = true; return; }
    std::vector<unsigned char> head;
    if (!read_file(g_mapsDir + "/textures/_puzzle.tex", head) || head.size() < 8) { if (!failedOnce) logf_("иконка кнопки: нет файла пазла"); failedOnce = true; return; }
    int w = 0, h = 0;
    memcpy(&w, head.data(), 4); memcpy(&h, head.data() + 4, 4);
    void* tex = make_texture("_puzzle");
    void* create = find_method_types(spK, "Create", {"Texture2D", "Rect", "Vector2"});
    void* setSprite = bearite_il2.class_get_method_from_name(imgK, "set_sprite", 1);
    void* setAspect = bearite_il2.class_get_method_from_name(imgK, "set_preserveAspect", 1);
    if (!tex || !create || !setSprite) { if (!failedOnce) logf_("иконка кнопки: не удалось создать спрайт (tex=%d create=%d set=%d)", tex != 0, create != 0, setSprite != 0); failedOnce = true; return; }
    float rect[4] = {0, 0, (float)w, (float)h};
    float pivot[2] = {0.5f, 0.5f};
    void* ca[3] = {tex, rect, pivot};
    void* sprite = inv(create, nullptr, ca);
    if (!sprite) return;
    bool inc = true;
    void* ta[2] = {tImg, &inc};
    void* arr = inv(F.get_comps_children, clone, ta);
    if (!arr) return;
    uintptr_t n = arr_len(arr);
    std::string names;
    void* pick = nullptr;
    for (uintptr_t i = 0; i < n && i < 12; ++i) {
        void* c = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!c) continue;
        std::string nm = name_of(c), low = nm;
        for (char& ch : low) ch = (char)tolower((unsigned char)ch);
        names += nm + " | ";
        if (i == 0) continue;   // корень — фон кнопки
        if (!pick && (low.find("icon") != std::string::npos || low.find("ico") != std::string::npos)) pick = c;
    }
    if (!pick && n > 1) pick = *(void**)arr_elem(arr, sizeof(void*), 1);
    logf_("иконка кнопки «Меню»: изображения [%s], выбрано %d", names.c_str(), pick != nullptr);
    if (!pick) return;
    void* sa[1] = {sprite};
    inv(setSprite, pick, sa);
    if (setAspect) { uint8_t on = 1; void* aa[1] = {&on}; inv(setAspect, pick, aa); }
}

#if defined(__arm__)
// arm32: перехват Button.OnPointerClick/OnSubmit через Dobby валит игру, поэтому нажатия ловим опросом:
// у кнопки спрашиваем Selectable.IsPressed() каждый кадр; «нажата → отпущена» = клик. Родной onClick кнопки заменяем пустым событием.
struct PmPoll { uintptr_t h = 0; void* go = nullptr; bool pressed = false; bool ach = false; };
PmPoll g_poll[2];
void* pm_button_comp(void* go) {
    if (!go || !F.get_comps_children || !PM.tButton) return nullptr;
    bool inc = true; void* a[2] = {PM.tButton, &inc};
    void* arr = inv(F.get_comps_children, go, a);
    return (arr && arr_len(arr) > 0) ? *(void**)arr_elem(arr, sizeof(void*), 0) : nullptr;
}
void pm_neutralize(void* go) {
    static void* kBtn = bearite_find_class("UnityEngine.UI", "Button");
    static void* getOn = kBtn ? bearite_il2.class_get_method_from_name(kBtn, "get_onClick", 0) : nullptr;
    static void* setOn = kBtn ? bearite_il2.class_get_method_from_name(kBtn, "set_onClick", 1) : nullptr;
    void* b = pm_button_comp(go);
    if (!b || !getOn || !setOn || !obj_new) return;
    void* ev = inv(getOn, b); if (!ev) return;
    void* k = obj_class(ev); void* ctor = k ? bearite_il2.class_get_method_from_name(k, ".ctor", 0) : nullptr;
    if (!ctor) return;
    void* ne = obj_new(k); if (!ne) return;
    inv(ctor, ne); void* a[1] = {ne}; inv(setOn, b, a);
}
void pm_register(int slot, void* go, bool ach) {
    if (g_poll[slot].h && target(g_poll[slot].h) == go) return;
    if (g_poll[slot].h) gch_free(g_poll[slot].h);
    g_poll[slot].h = gch_new(go, 0); g_poll[slot].go = go; g_poll[slot].pressed = false; g_poll[slot].ach = ach;
    pm_neutralize(go);
    logf_("кнопка %s: нажатия ловим опросом", ach ? "«Достижения»" : "«Меню»");
}
void pm_poll() {
    static void* kSel = bearite_find_class("UnityEngine.UI", "Selectable");
    static void* isPressed = kSel ? bearite_il2.class_get_method_from_name(kSel, "IsPressed", 0) : nullptr;
    if (!g_pmOpen || !isPressed) { for (auto& p : g_poll) { if (p.h) gch_free(p.h); p.h = 0; p.go = nullptr; p.pressed = false; } return; }
    for (auto& p : g_poll) {
        if (!p.h) continue;
        p.go = target(p.h);
        if (!p.go || !F.go_transform || !inv(F.go_transform, p.go)) { gch_free(p.h); p.h = 0; p.go = nullptr; p.pressed = false; continue; }
        void* b = pm_button_comp(p.go);
        if (!b) { p.pressed = false; continue; }
        void* r = inv(isPressed, b);
        bool now = r && *(const bool*)obj_unbox(r);
        if (p.pressed && !now) { if (p.ach) pm_ach_clicked(); else pm_clicked(); }
        p.pressed = now;
    }
}
#endif

bool g_pmSetup = false;   // пока наша кнопка не поставлена, шагаем часто, чтобы перестройка паузы была незаметной
void pm_tick(long long now, bool force) {
    if (!g_pmOpen || (!force && now - g_pmLast < (g_pmSetup ? 30 : 300))) return;
    g_pmLast = now;
    pm_init();
    if (!PM.tButton || !F.instantiate_parent || !F.get_parent) { if (g_pmTries++ == 0) pm_status("fail\tнет нужных методов"); return; }
    std::vector<PmBtn> v;
    pm_scan(v);
    {   // убираем кнопку «Оцените игру!»; раскладка пересчитается к следующему шагу, поэтому остальное делаем потом
        bool hid = false;
        for (auto& b : v) {
            if (b.name == "BeariteMenuButton" || !pm_is_rate(b.text)) continue;
            if (F.set_active) { bool off = false; void* sa[1] = {&off}; inv(F.set_active, b.go, sa); hid = true; logf_("кнопка «%s» убрана из паузы", b.text.c_str()); }
        }
        if (hid) return;
    }
    PmBtn *mine = nullptr, *tgt = nullptr;
    for (auto& b : v) {
        if (b.name == "BeariteMenuButton") mine = &b;
        else if (!tgt && pm_is_achievements(b.text)) tgt = &b;
    }
#if defined(__arm__)
    if (tgt) pm_register(1, tgt->go, true);
    if (mine) pm_register(0, mine->go, false);
#endif
    if (mine || tgt) g_pmMiss = 0;
    if (mine) { g_pmSetup = false; pm_set_text(mine->go, "Меню"); return; }
    if (!tgt) {
        // игра закрывает паузу без EnablePauseMenu(false): панель просто гаснет, и кнопок паузы в сцене больше нет
        if (++g_pmMiss >= 8) {
            g_pmOpen = false; g_pmMiss = 0; g_pmSetup = false;
            std::string path = g_mapsDir + "/_menu", tmp = g_mapsDir + "/.menu.tmp";
            if (FILE* f = fopen(tmp.c_str(), "w")) { fputs("0", f); fclose(f); rename(tmp.c_str(), path.c_str()); }
            logf_("меню паузы игры: закрыто (панель исчезла)");
            return;
        }
        if (g_pmTries < 4) {
            logf_("кнопка «Достижения» не найдена; кнопок в сцене: %d", (int)v.size());
            for (auto& b : v) logf_("  кнопка «%s» объект «%s» (%.0f; %.0f)", b.text.c_str(), b.name.c_str(), b.p[0], b.p[1]);
        }
        if (++g_pmTries >= 4) pm_status("fail\tкнопка Достижения не найдена");
        return;
    }
    // ближайшая кнопка под ней в той же колонке — задаёт шаг между кнопками
    float step = 0;
    float best = 1e30f;
    for (auto& b : v) {
        if (&b == tgt || b.name == "BeariteMenuButton") continue;
        float dx = fabsf(b.p[0] - tgt->p[0]), dy = tgt->p[1] - b.p[1];
        if (dx > fmaxf(6.f, fabsf(tgt->p[0]) * 0.02f) || dy <= 1.f) continue;
        if (dy < best) { best = dy; step = dy; }
    }
    if (step <= 0) { logf_("под кнопкой «Достижения» нет соседней кнопки: не знаю шаг"); if (++g_pmTries >= 4) pm_status("fail\tнет соседней кнопки"); return; }
    void* parent = inv(F.get_parent, tgt->tr);
    void* a[2] = {tgt->go, parent};
    void* clone = inv(F.instantiate_parent, nullptr, a);
    if (!clone) { if (++g_pmTries >= 4) pm_status("fail\tInstantiate не удался"); return; }
    void* ctr = F.go_transform ? inv(F.go_transform, clone) : nullptr;
    if (!ctr) { if (++g_pmTries >= 4) pm_status("fail\tнет transform у копии"); return; }
    if (F.set_name) { void* b[1] = {bearite_il2.string_new("BeariteMenuButton")}; inv(F.set_name, clone, b); }
    if (PM.sibGet && PM.sibSet) {  // если кнопки лежат в VerticalLayoutGroup, копия встанет на место оригинала и сдвинет его вниз
        void* si = inv(PM.sibGet, tgt->tr);
        if (si) { int idx = *(const int*)obj_unbox(si) + 1; void* sa[1] = {&idx}; inv(PM.sibSet, ctr, sa); }
    }
    V3 np{tgt->p[0], tgt->p[1] + step, tgt->p[2]};
    void* pa[1] = {&np};
    inv(F.set_position, ctr, pa);
    pm_set_text(clone, "Меню");
    // у надписей кнопки есть TranslateUI (ключ перевода): без его удаления игра вернёт «Достижения»
    static void* tTrCached = type_of("", "TranslateUI");
    if (void* tTr = tTrCached) if (F.get_comps_children && F.destroy_imm) {
        bool inc = true;
        void* ta[2] = {tTr, &inc};
        if (void* arr = inv(F.get_comps_children, clone, ta)) {
            uintptr_t n = arr_len(arr);
            std::vector<void*> list;
            for (uintptr_t i = 0; i < n && i < 16; ++i) if (void* c = *(void**)arr_elem(arr, sizeof(void*), i)) list.push_back(c);
            for (void* c : list) { void* da[1] = {c}; inv(F.destroy_imm, nullptr, da); }
        }
    }
    pm_set_text(clone, "Меню");
    pm_set_icon(clone);
#if defined(__arm__)
    pm_register(0, clone, false);
#endif
    if (F.set_active) { bool on = true; void* sa[1] = {&on}; inv(F.set_active, clone, sa); }
    char buf[160];
    snprintf(buf, sizeof buf, "ok\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f", np.x, np.y, tgt->p[0], tgt->p[1], step);
    g_pmSetup = false;
    pm_status(buf);
    logf_("кнопка «Меню» скопирована из «%s»: (%.0f; %.0f), шаг %.0f", tgt->text.c_str(), np.x, np.y, step);
}

long long g_lastTick = 0, g_lastSlow = 0;
std::string g_lastCam;


// ------------------------------------------------------------------ гардероб: свои аксессуары на медведе
// Лаунчер пишет filesDir/wardrobe.cfg: по строке на аксессуар «id<TAB>meshId<TAB>слот<TAB>ox<TAB>oy<TAB>oz<TAB>масштаб<TAB>цвет<TAB>rx<TAB>ry<TAB>rz».
// Слоты: head, face, back, hand_l, hand_r, foot_l, foot_r. Меш — как у пропов сообщества (maps/props/<meshId>.mesh).
struct WAcc { std::string id, mesh, slot; float off[3], sc, rot[3]; unsigned color; uintptr_t h = 0; int parentId = 0; };
std::vector<WAcc> g_wDesired;
std::vector<WAcc> g_wLive;
long long g_wMtime = -1, g_wLast = 0;

void* field_obj(void* obj, const char* name) {
    static auto ff = sym<void* (*)(void*, const char*)>("il2cpp_class_get_field_from_name");
    static auto fg = sym<void (*)(void*, void*, void*)>("il2cpp_field_get_value");
    if (!obj || !ff || !fg) return nullptr;
    void* fl = ff(obj_class(obj), name);
    if (!fl) return nullptr;
    void* out = nullptr;
    fg(obj, fl, &out);
    return out;
}

void w_kill(WAcc& a) {
    if (a.h) { if (void* go = target(a.h)) { void* d[1] = {go}; inv(F.destroy, nullptr, d); } gch_free(a.h); a.h = 0; }
}
void w_drop_all() { for (auto& a : g_wLive) w_kill(a); g_wLive.clear(); }

void w_read_cfg() {
    std::string path = g_mapsDir + "/../wardrobe.cfg";
    struct stat st{};
    long long mt = stat(path.c_str(), &st) == 0 ? (long long)st.st_mtime * 1000 + st.st_mtim.tv_nsec / 1000000 : 0;
    if (mt == g_wMtime) return;
    g_wMtime = mt;
    g_wDesired.clear();
    std::vector<unsigned char> raw;
    if (mt && read_file(path, raw)) {
        std::string t(raw.begin(), raw.end()); size_t pos = 0;
        while (pos < t.size()) {
            size_t e = t.find('\n', pos); if (e == std::string::npos) e = t.size();
            std::string line = t.substr(pos, e - pos); pos = e + 1;
            std::vector<std::string> f; size_t q = 0;
            while (true) { size_t z = line.find('\t', q); if (z == std::string::npos) { f.push_back(line.substr(q)); break; } f.push_back(line.substr(q, z - q)); q = z + 1; }
            if (f.size() < 8) continue;
            WAcc a; a.id = f[0]; a.mesh = f[1]; a.slot = f[2];
            a.off[0] = (float)atof(f[3].c_str()); a.off[1] = (float)atof(f[4].c_str()); a.off[2] = (float)atof(f[5].c_str());
            a.sc = (float)atof(f[6].c_str()); if (a.sc <= 0) a.sc = 1;
            a.color = (unsigned)strtoul(f[7].c_str(), nullptr, 16);
            for (int i = 0; i < 3; ++i) a.rot[i] = f.size() > 8 + i ? (float)atof(f[8 + i].c_str()) : 0.f;
            g_wDesired.push_back(a);
        }
    }
    logf_("гардероб: аксессуаров в конфиге %d", (int)g_wDesired.size());
    w_drop_all();   // пересоздадим по новому списку
}

/** Transform, к которому крепится слот: у BearCosmetics — голова и тело, у BearTransformReferences — руки и ноги. */
void* w_anchor(void* playerTr, const std::string& slot) {
    static void *tCos = nullptr, *tRef = nullptr;
    if (!tCos) tCos = type_of("", "BearCosmetics");
    if (!tRef) tRef = type_of("", "BearTransformReferences");
    if (!playerTr || !F.get_comps_children || !F.get_gameobject) return nullptr;
    void* roots[2] = {playerTr, F.get_root ? inv(F.get_root, playerTr) : nullptr};
    bool wantRef = slot.rfind("hand", 0) == 0 || slot.rfind("foot", 0) == 0;
    void* ty = wantRef ? tRef : tCos;
    if (!ty) return nullptr;
    for (void* r : roots) {
        void* go = r ? inv(F.get_gameobject, r) : nullptr;
        if (!go) continue;
        uint8_t inc = 1; void* a[2] = {ty, &inc};
        void* arr = inv(F.get_comps_children, go, a);
        if (!arr || !arr_len(arr)) continue;
        void* comp = *(void**)arr_elem(arr, sizeof(void*), 0);
        const char* fn = (slot == "back" || slot == "body") ? "bodyTransform" : (wantRef ? (slot == "hand_l" ? "leftHand" : slot == "hand_r" ? "rightHand" : slot == "foot_l" ? "leftFoot" : "rightFoot") : "headTransform");
        if (void* t = field_obj(comp, fn)) return t;
    }
    return nullptr;
}



/** Разведка экрана гардероба: дерево объектов от корня холста StudioUI (имя, активность, есть ли кнопка), чтобы встроить свою кнопку и вкладку прямо в игру. */
void w_dump_studio() {
    static bool done = false;
    if (done) return;
    done = true;
    static void* tBtn = type_of("UnityEngine.UI", "Button");
    void* tSt = type_of("", "StudioUI");
    void* arr = tSt ? find_objects(tSt) : nullptr;
    void* ui = arr && arr_len(arr) ? *(void**)arr_elem(arr, sizeof(void*), 0) : nullptr;
    void* tr = ui && F.get_transform ? inv(F.get_transform, ui) : nullptr;
    void* top = tr;
    for (int i = 0; i < 12 && top && F.get_parent; ++i) { void* p = inv(F.get_parent, top); if (!p) break; top = p; }
    static void* mChild = nullptr;
    if (!mChild) if (void* trk = bearite_find_class("UnityEngine", "Transform")) mChild = bearite_il2.class_get_method_from_name(trk, "GetChild", 1);
    if (!top || !mChild || !F.get_child_count) { logf_("разведка гардероба: нет корня/методов"); return; }
    int lines = 0;
    std::function<void(void*, int, const std::string&)> walk = [&](void* t, int depth, const std::string& path) {
        if (lines >= 420 || depth > 7) return;
        std::string nm = name_of(t);
        std::string full = path + "/" + nm;
        void* go = F.get_gameobject ? inv(F.get_gameobject, t) : nullptr;
        bool act = false;
        if (go && F.get_active) { void* r = inv(F.get_active, go); act = r && *(const uint8_t*)obj_unbox(r); }
        bool btn = false;
        if (go && tBtn && F.get_component) { void* b[1] = {tBtn}; btn = inv(F.get_component, go, b) != nullptr; }
        void* cn = inv(F.get_child_count, t);
        int n = cn ? *(const int*)obj_unbox(cn) : 0;
        if (depth <= 4 || btn) { logf_("UI %s%s%s n=%d", full.c_str(), act ? "" : " [off]", btn ? " [Button]" : "", n); ++lines; }
        for (int i = 0; i < n && i < 40; ++i) { void* a[1] = {&i}; void* c = inv(mChild, t, a); if (c) walk(c, depth + 1, full); }
    };
    walk(top, 0, "");
}

/** Открыт ли экран гардероба игры (активное главное окно StudioUI): лаунчер по файлу maps/_studio рисует свою кнопку «Каталог». */
int g_studioOn = 0;
volatile long long g_studioKick = 0;   // StudioUI.OnEnable: экран гардероба только что включили
void (*o_studio_enable)(void*, const void*) = nullptr;
void h_studio_enable(void* self, const void* mi) { if (o_studio_enable) o_studio_enable(self, mi); g_studioKick = now_ms(); }
bool ws_alive(void* go);
void* tr_child(void* t, int i);
int tr_children(void* t);
void w_studio_flag(long long now) {
    static long long last = 0; static int cur = -1;
    static uintptr_t hMain = 0;   // кэш: объект «Main» экрана гардероба (искать FindObjectsOfType каждый раз — тяжело и лагает)
    bool kicked = g_studioKick != 0;
    if (!kicked && now - last < 700) return;
    last = now;
    if (kicked) { g_studioKick = 0;  }
    if (g_pmOpen) return;   // пока открыта пауза, в сцене ничего не трогаем
    static void* tSt = nullptr; static void* mAH = nullptr;
    if (!tSt) tSt = type_of("", "StudioUI");
    if (!mAH) if (void* gk = goClass_()) mAH = bearite_il2.class_get_method_from_name(gk, "get_activeInHierarchy", 0);
    int on = 0;
    if (g_scene == "hub" && tSt && mAH) {
        void* mainGo = hMain ? target(hMain) : nullptr;
        if (mainGo && !ws_alive(mainGo)) { gch_free(hMain); hMain = 0; mainGo = nullptr; }
        static long long lastFind = 0; static std::string findScene;
        if (findScene != g_scene) { findScene = g_scene; lastFind = 0; }   // вход в хаб: ищем сразу
        if (!mainGo && (kicked || now - lastFind > 1000)) {
            lastFind = now;
            void* arr = find_objects(tSt);
            void* ui = arr && arr_len(arr) ? *(void**)arr_elem(arr, sizeof(void*), 0) : nullptr;
            void* win = ui ? field_obj(ui, "mainScreen") : nullptr;   // главное окно гардероба (как в версии, где это работало)
            mainGo = win && F.get_gameobject ? inv(F.get_gameobject, win) : nullptr;
            if (!mainGo && ui && F.get_gameobject) mainGo = inv(F.get_gameobject, ui);
            { static int nl = 0; if (mainGo || nl++ < 3) logf_("гардероб: поиск экрана — %s", mainGo ? "найден" : "пока не найден"); }
            if (mainGo) hMain = gch_new(mainGo, 0);
        }
        if (mainGo) { void* r = inv(mAH, mainGo); on = r && *(const uint8_t*)obj_unbox(r) ? 1 : 0; }
    }
    g_studioOn = on;
    if (on && cur != 1) w_dump_studio();
    if (on != cur) {
        cur = on;
        if (FILE* f = fopen((g_mapsDir + "/_studio").c_str(), "w")) { fputs(on ? "1" : "0", f); fclose(f); }
        logf_("гардероб игры: %s", on ? "открыт" : "закрыт");
    }
}

// [HIVE-SCAN] Вход в улей в мультиплеере закрыт невидимым блоком (коллайдер) со знаком запрета. Ищем в хабе коллайдеры, в пути которых есть «hive»
// и слова про блок/запрет, пишем их в лог и выключаем (платформы телепорта, пол и стены не трогаем).
static bool hive_has(const std::string& low, const char* const* ws, size_t n) { for (size_t i = 0; i < n; ++i) if (low.find(ws[i]) != std::string::npos) return true; return false; }
void hive_block_tick(long long now) {
    static long long last = 0, lastFast = 0; static std::unordered_set<int> seen; static std::string sceneSeen;
    static std::vector<uintptr_t> hBlk; static int reLog = 0;   // объекты-блокеры: игра включает их заново при входе в комнату, поэтому держим и выключаем снова
    if (g_scene != "hub") {
        if (!seen.empty() || !sceneSeen.empty()) { seen.clear(); sceneSeen.clear(); }
        for (uintptr_t h : hBlk) gch_free(h);
        hBlk.clear();
        return;
    }
    if (!hBlk.empty() && now - lastFast >= 400 && F.set_active && F.get_active) {
        lastFast = now;
        for (size_t i = 0; i < hBlk.size();) {
            void* go = target(hBlk[i]);
            if (!go || !ws_alive(go)) { gch_free(hBlk[i]); hBlk.erase(hBlk.begin() + i); continue; }
            void* r = inv(F.get_active, go);
            if (r && *(const uint8_t*)obj_unbox(r)) {
                bool offv = false; void* sa[1] = {&offv}; inv(F.set_active, go, sa);
                if (reLog++ < 20) logf_("улей: игра снова включила блок «%s», выключаю", name_of(go).c_str());
            }
            ++i;
        }
    }
    if (now - last < 2000) return;
    last = now;
    if (!F.type_collider || !F.get_transform || !F.get_parent || !F.col_get_enabled || !F.collider_enabled) return;
    void* arr = find_objects(F.type_collider);
    if (!arr) return;
    static const char* const blockW[] = {"block", "barrier", "forbid", "lock", "closed", "deny", "disable", "multi", "invisible", "restrict", "prohibit", "blocker"};
    static const char* const keepW[] = {"plate", "tele", "portal", "floor", "ground", "terrain", "wall", "stair", "road", "platform"};
    static const char* const hiveW[] = {"hive", "улей"};
    uintptr_t cnt = arr_len(arr);
    if (cnt > 20000) cnt = 20000;
    int logged = 0, off = 0;
    for (uintptr_t i = 0; i < cnt; ++i) {
        void* o = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!o) continue;
        int id = inst_id(o);
        if (id && seen.count(id)) continue;
        void* tr = inv(F.get_transform, o);
        if (!tr) continue;
        std::string path, own = name_of(tr);
        void* t = tr;
        for (int d = 0; d < 8 && t; ++d) { path = name_of(t) + (path.empty() ? "" : "/" + path); t = inv(F.get_parent, t); }
        std::string low = path;
        for (auto& ch : low) ch = (char)tolower((unsigned char)ch);
        if (!hive_has(low, hiveW, 2)) continue;
        if (id) seen.insert(id);
        bool en = false;
        { void* r = inv(F.col_get_enabled, o); en = r && *(const uint8_t*)obj_unbox(r); }
        if (logged < 60) { ++logged; logf_("улей: коллайдер «%s» %s", path.c_str(), en ? "включён" : "выключен"); }
        if (!en) continue;
        bool blockish = hive_has(low, blockW, sizeof(blockW) / sizeof(blockW[0]));
        bool keep = hive_has(low, keepW, sizeof(keepW) / sizeof(keepW[0]));
        if (blockish && !keep) {
            uint8_t zero = 0; void* c[1] = {&zero};
            inv(F.collider_enabled, o, c);
            ++off;
            logf_("улей: отключаю блок «%s»", path.c_str());
            // сам объект блока и его родитель («…Blocker» с табличкой запрета) гасим и запоминаем: игра включит их снова в мультиплеере
            if (low.find("blocker") != std::string::npos && F.get_gameobject && F.set_active && hBlk.size() < 6) {
                void* cgo = inv(F.get_gameobject, o);
                void* ptr = inv(F.get_parent, tr);
                void* pgo = ptr ? inv(F.get_gameobject, ptr) : nullptr;
                bool offv = false; void* sa[1] = {&offv};
                for (void* g : {pgo, cgo}) if (g) { inv(F.set_active, g, sa); hBlk.push_back(gch_new(g, 0)); }
                logf_("улей: объект блока выключен и под присмотром (%zu)", hBlk.size());
            }
        }
    }
    if (off) logf_("улей: отключено блоков %d", off);
}

// [HIVE-SCAN] Только чтение: состояние голосования (VoteManager) и платформ входа на уровни (LevelEntrance: сцена, ключ названия, открыт ли, выбирают ли сейчас).
// Раз в секунду в хабе, строка пишется при изменении (не больше 60 раз). Нужно, чтобы увидеть, на каком шаге застревает улей в мультиплеере.
void hive_vote_diag(long long now) {
    static long long last = 0; static std::string prev; static int logs = 0;
    if (g_scene != "hub" || logs >= 60 || now - last < 1000) return;
    last = now;
    static void *kVM = nullptr, *kLE = nullptr, *tLE = nullptr, *tVM = nullptr;
    static void *mIsVoting = nullptr, *mVType = nullptr, *mVData = nullptr, *mVPlayers = nullptr, *mShould = nullptr, *mUnlocked = nullptr, *mSelecting = nullptr;
    if (!kVM) {
        kVM = bearite_find_class("", "VoteManager"); kLE = bearite_find_class("", "LevelEntrance");
        tVM = type_of("", "VoteManager"); tLE = type_of("", "LevelEntrance");
        if (kVM) { mIsVoting = bearite_il2.class_get_method_from_name(kVM, "IsVoting", 0); mVType = bearite_il2.class_get_method_from_name(kVM, "GetCurrentVoteType", 0);
                   mVData = bearite_il2.class_get_method_from_name(kVM, "GetCurrentVoteAdditionalData", 0); mVPlayers = bearite_il2.class_get_method_from_name(kVM, "GetVotingPlayerCount", 0);
                   mShould = bearite_il2.class_get_method_from_name(kVM, "ShouldLocalPlayerVote", 0); }
        if (kLE) { mUnlocked = bearite_il2.class_get_method_from_name(kLE, "IsUnlocked", 0); mSelecting = bearite_il2.class_get_method_from_name(kLE, "IsSelectingLevel", 0); }
        logf_("улей-голосование: VoteManager=%d LevelEntrance=%d", kVM != nullptr, kLE != nullptr);
    }
    auto bl = [&](void* m, void* o) -> int { if (!m || !o) return -1; void* r = inv(m, o); return r ? (int)(*(const uint8_t*)obj_unbox(r)) : -1; };
    auto in = [&](void* m, void* o) -> int { if (!m || !o) return -1; void* r = inv(m, o); return r ? *(const int*)obj_unbox(r) : -1; };
    std::string cur; char b[200];
    if (tVM) if (void* arr = find_objects(tVM)) if (arr_len(arr) > 0) {
        void* o = *(void**)arr_elem(arr, sizeof(void*), 0);
        if (o) { snprintf(b, sizeof b, "голосование: идёт=%d тип=%d данные=%d игроков=%d мне_голосовать=%d; ", bl(mIsVoting, o), in(mVType, o), bl(mVData, o), in(mVPlayers, o), bl(mShould, o)); cur += b; }
    }
    if (tLE) if (void* arr = find_objects(tLE)) {
        uintptr_t n = arr_len(arr); if (n > 30) n = 30;
        for (uintptr_t i = 0; i < n; ++i) {
            void* o = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!o) continue;
            void* ld = field_obj(o, "levelData");
            std::string sc = ld ? utf8(field_obj(ld, "sceneName")) : std::string("?");
            snprintf(b, sizeof b, "[%s id%d о%d в%d з%d] ", sc.c_str(), ld ? (int)((uintptr_t)field_obj(ld, "levelId") & 0xFFFF) : -1, bl(mUnlocked, o), bl(mSelecting, o), field_obj(o, "_activePlayer") != nullptr);
            cur += b;
        }
    }
    if (cur != prev) { prev = cur; ++logs; logf_("улей-голосование: %s", cur.c_str()); }
}

// [HIVE-SCAN] В мультиплеере голосование за улей идёт с номером уровня 0 («ui_level 0»), и после «принять» игра не находит платформу — уровень не стартует.
// Следим за голосованием «начать уровень» (VoteManager): когда оно закончилось, принятых больше отклонённых, игра сама не запустила уровень (нет LevelEntrance.LoadLevel)
// и на платформе улья номер уровня совпадает с номером голосования — запускаем уровень сами (LevelEntrance.LoadLevel() на платформе улья). Каждый клиент делает это у себя.
long long tp_load_start();   // определена после g_tp
void hive_force_tick(long long now) {
    static long long last = 0, pendAt = 0; static bool was = false, pend = false; static int vType = 0, vData = 0, acc = 0, dec = 0, pAcc = 0, pDec = 0, pData = 0, tries = 0;
    if (g_scene != "hub" || now - last < 300) return;
    last = now;
    static void *kVM = nullptr, *tVM = nullptr, *tLE = nullptr, *kLE = nullptr, *mIsV = nullptr, *mType = nullptr, *mData = nullptr, *mCount = nullptr, *mLoad = nullptr;
    if (!kVM) {
        kVM = bearite_find_class("", "VoteManager"); tVM = type_of("", "VoteManager"); kLE = bearite_find_class("", "LevelEntrance"); tLE = type_of("", "LevelEntrance");
        if (kVM) { mIsV = bearite_il2.class_get_method_from_name(kVM, "IsVoting", 0); mType = bearite_il2.class_get_method_from_name(kVM, "GetCurrentVoteType", 0);
                   mData = bearite_il2.class_get_method_from_name(kVM, "GetCurrentVoteAdditionalData", 0); mCount = bearite_il2.class_get_method_from_name(kVM, "GetVoteCount", 1); }
        if (kLE) mLoad = bearite_il2.class_get_method_from_name(kLE, "LoadLevel", 0);
    }
    if (!tVM || !tLE || !mIsV || !mType || !mData || !mCount || !mLoad) return;
    void* arr = find_objects(tVM);
    void* vm = arr && arr_len(arr) > 0 ? *(void**)arr_elem(arr, sizeof(void*), 0) : nullptr;
    if (!vm) return;
    void* r = inv(mIsV, vm);
    bool voting = r && *(const uint8_t*)obj_unbox(r);
    if (voting) {
        was = true;
        void* t = inv(mType, vm); vType = t ? *(const int*)obj_unbox(t) : 0;
        void* d = inv(mData, vm); vData = d ? (int)*(const uint8_t*)obj_unbox(d) : 0;
        int one = 1, two = 2; void* a1[1] = {&one}; void* a2[1] = {&two};
        void* ra = inv(mCount, vm, a1); void* rd = inv(mCount, vm, a2);
        if (ra) acc = *(const int*)obj_unbox(ra);
        if (rd) dec = *(const int*)obj_unbox(rd);
        return;
    }
    if (was) {
        was = false;
        if (vType == 1) { pend = true; pendAt = now; pAcc = acc; pDec = dec; pData = vData; logf_("улей-запуск: голосование «начать уровень» закончилось (номер %d, за %d, против %d)", pData, pAcc, pDec); }
        acc = dec = 0;
    }
    if (!pend || now - pendAt < 3000) return;
    pend = false;
    if (pAcc <= pDec) { logf_("улей-запуск: голосование не принято, ничего не делаю"); return; }
    if (tp_load_start() >= pendAt) { logf_("улей-запуск: игра сама запустила уровень, не вмешиваюсь"); return; }
    void* ents = find_objects(tLE);
    uintptr_t n = ents ? arr_len(ents) : 0; if (n > 30) n = 30;
    for (uintptr_t i = 0; i < n; ++i) {
        void* o = *(void**)arr_elem(ents, sizeof(void*), i);
        if (!o) continue;
        void* ld = field_obj(o, "levelData");
        if (!ld) continue;
        std::string sc = utf8(field_obj(ld, "sceneName"));
        int id = (int)((uintptr_t)field_obj(ld, "levelId") & 0xFFFF);
        if (sc != "hive" || id != pData) continue;
        if (tries++ >= 6) { logf_("улей-запуск: слишком много попыток, остановлено"); return; }
        logf_("улей-запуск: игра не запустила улей (номер %d), запускаю LevelEntrance.LoadLevel на платформе улья", pData);
        inv(mLoad, o);
        return;
    }
    logf_("улей-запуск: платформа улья с номером %d не найдена", pData);
}

void w_tick(long long now) {
    w_studio_flag(now);
    try { hive_block_tick(now); } catch (...) {}
    try { hive_force_tick(now); } catch (...) {}
    try { hive_vote_diag(now); } catch (...) {}
    if (g_pmOpen) return;
    if (now - g_wLast < 700) return;
    g_wLast = now;
    w_read_cfg();
    static std::string lastScene;
    if (lastScene != g_scene) { lastScene = g_scene; w_drop_all(); }
    if (g_wDesired.empty()) { if (!g_wLive.empty()) w_drop_all(); return; }
    void* ptr = g_player ? target(g_player) : nullptr;
    if (!ptr) ptr = pick_player(now);
    if (!ptr) return;
    static void *mLP = nullptr, *mLE = nullptr, *mLS = nullptr, *mSP = nullptr;
    if (!mLP) if (void* trk = bearite_find_class("UnityEngine", "Transform")) {
        mLP = bearite_il2.class_get_method_from_name(trk, "set_localPosition", 1);
        mLE = bearite_il2.class_get_method_from_name(trk, "set_localEulerAngles", 1);
        mLS = bearite_il2.class_get_method_from_name(trk, "set_localScale", 1);
    }
    if (!mLP || !mLS || !F.create_primitive || !F.go_transform || !F.set_parent) return;
    for (auto& d : g_wDesired) {
        WAcc* live = nullptr;
        for (auto& l : g_wLive) if (l.id == d.id) live = &l;
        void* anchor = w_anchor(ptr, d.slot);
        if (!anchor) continue;
        void* go = live && live->h ? target(live->h) : nullptr;
        void* tr = go ? inv(F.go_transform, go) : nullptr;
        if (live && !tr) { w_kill(*live); for (size_t i = 0; i < g_wLive.size(); ++i) if (&g_wLive[i] == live) { g_wLive.erase(g_wLive.begin() + i); break; } live = nullptr; }
        if (!live) {
            int t = 3; void* a[1] = {&t}; bool ok = false;
            go = inv(F.create_primitive, nullptr, a, &ok);
            if (!go) continue;
            if (!apply_custom_mesh(go, d.mesh)) { void* da[1] = {go}; inv(F.destroy, nullptr, da); continue; }
            if (F.type_collider && F.get_component && F.destroy_imm) {   // аксессуар не должен толкаться: убираем коллайдер
                void* b[1] = {F.type_collider};
                if (void* col = inv(F.get_component, go, b)) { void* da[1] = {col}; bool ok2 = false; inv(F.destroy_imm, nullptr, da, &ok2); }
            }
            bool textured = false;
            {   // у аксессуара есть текстура (из архива) — кладём её как у обычных пропов
                std::vector<unsigned char> th;
                if (read_file(g_mapsDir + "/textures/cp_" + d.mesh + ".tex", th) && th.size() > 8) {
                    Live L; Obj o; o.tex = "cp_" + d.mesh; o.tile[0] = o.tile[1] = 1.f;
                    apply_texture(L, go, o); textured = true;
                }
            }
            if (!textured && F.type_renderer && F.get_component && F.get_material && F.set_color) {
                void* b[1] = {F.type_renderer};
                void* rend = inv(F.get_component, go, b);
                void* mat = rend ? inv(F.get_material, rend) : nullptr;
                if (mat) { Col c{((d.color >> 16) & 255) / 255.f, ((d.color >> 8) & 255) / 255.f, (d.color & 255) / 255.f, 1.f}; void* a2[1] = {&c}; inv(F.set_color, mat, a2); }
            }
            g_wLive.push_back(d);
            live = &g_wLive.back();
            live->h = gch_new(go, 0);
            tr = inv(F.go_transform, go);
            logf_("гардероб: «%s» создан (слот %s)", d.id.c_str(), d.slot.c_str());
        }
        if (!tr) continue;
        int aid = inst_id(anchor);
        if (live->parentId != aid) {
            void* a[1] = {anchor}; inv(F.set_parent, tr, a);
            live->parentId = aid;
            { void* b[1] = {const_cast<float*>(d.off)}; inv(mLP, tr, b); }
            if (mLE) { void* b[1] = {const_cast<float*>(d.rot)}; inv(mLE, tr, b); }
            float sc3[3] = {d.sc, d.sc, d.sc}; void* b3[1] = {sc3}; inv(mLS, tr, b3);
        }
    }
    // убрать то, чего больше нет в конфиге (конфиг при изменении и так пересоздаётся целиком)
}

// ------------------------------------------------------------------ свой каталог внутри гардероба игры
// Кнопка-вешалка — копия родной кнопки «?» (Help) под ней; по нажатию сетка предметов показывает наши аксессуары (копии родных ячеек),
// нажатие на ячейку надевает/снимает, нажатие на любую вкладку игры возвращает её обычные предметы. Нажатия ловим опросом IsPressed.
struct WsPoll { uintptr_t h = 0; bool pressed = false; int kind = 0; std::string id; };   // kind: 0 вешалка, 1 ячейка, 2 вкладка игры
std::vector<WsPoll> g_ws;
bool g_wsMode = false;
std::vector<uintptr_t> g_wsHidden;
long long g_wsLast = 0;
bool g_wsLogged = false;

bool ws_alive(void* go) { return go && F.go_transform && inv(F.go_transform, go) != nullptr; }

void* tr_child(void* t, int i) {
    static void* m = nullptr;
    if (!m) if (void* trk = bearite_find_class("UnityEngine", "Transform")) m = bearite_il2.class_get_method_from_name(trk, "GetChild", 1);
    if (!m || !t) return nullptr;
    void* a[1] = {&i};
    return inv(m, t, a);
}
int tr_children(void* t) { void* c = t && F.get_child_count ? inv(F.get_child_count, t) : nullptr; return c ? *(const int*)obj_unbox(c) : 0; }

void* ws_button(void* go) {
    pm_init();
    if (!go || !F.get_comps_children || !PM.tButton) return nullptr;
    bool inc = true; void* a[2] = {PM.tButton, &inc};
    void* arr = inv(F.get_comps_children, go, a);
    return (arr && arr_len(arr) > 0) ? *(void**)arr_elem(arr, sizeof(void*), 0) : nullptr;
}

struct WsItem { std::string id, name, slot; float off[3]; float sc; float rot[3]; unsigned color; };

std::vector<WsItem> ws_items() {
    std::vector<WsItem> out;
    std::string dir = g_mapsDir + "/props";
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() < 6 || n.substr(n.size() - 5) != ".mesh") continue;
        WsItem it; it.id = n.substr(0, n.size() - 5); it.name = it.id; it.slot = "head";
        it.off[0] = 0; it.off[1] = 0.6f; it.off[2] = 0; it.sc = 1; it.rot[0] = it.rot[1] = it.rot[2] = 0; it.color = 0xFFFFFF;
        std::vector<unsigned char> b;
        if (read_file(dir + "/" + it.id + ".name", b) && !b.empty()) { std::string t(b.begin(), b.end()); while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back(); if (!t.empty()) it.name = t; }
        if (read_file(dir + "/" + it.id + ".acc", b) && !b.empty()) {
            std::string t(b.begin(), b.end()); std::vector<std::string> f; size_t q = 0;
            while (true) { size_t z = t.find('|', q); if (z == std::string::npos) { f.push_back(t.substr(q)); break; } f.push_back(t.substr(q, z - q)); q = z + 1; }
            if (f.size() >= 9) {
                it.slot = f[0];
                for (int i = 0; i < 3; ++i) { it.off[i] = (float)atof(f[1 + i].c_str()); it.rot[i] = (float)atof(f[5 + i].c_str()); }
                it.sc = (float)atof(f[4].c_str()); if (it.sc <= 0) it.sc = 1;
                it.color = (unsigned)strtoul(f[8].c_str(), nullptr, 16);
            }
        }
        {   // одна и та же модель, установленная под разными id (файлом и из релиза), — показываем один раз
            struct stat st{};
            long long sz = stat((dir + "/" + n).c_str(), &st) == 0 ? (long long)st.st_size : 0;
            bool dup = false;
            for (auto& o : out) { struct stat s2{}; if (o.name == it.name && stat((dir + "/" + o.id + ".mesh").c_str(), &s2) == 0 && (long long)s2.st_size == sz) dup = true; }
            if (dup) continue;
        }
        out.push_back(it);
    }
    closedir(d);
    std::sort(out.begin(), out.end(), [](const WsItem& a, const WsItem& b) { return a.name < b.name; });
    return out;
}

std::vector<std::string> ws_worn() {
    std::vector<std::string> v; std::vector<unsigned char> b;
    if (read_file(g_mapsDir + "/../wardrobe.sel", b)) {
        std::string t(b.begin(), b.end()); size_t pos = 0;
        while (pos < t.size()) { size_t e = t.find('\n', pos); if (e == std::string::npos) e = t.size(); std::string l = t.substr(pos, e - pos); pos = e + 1; while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back(); if (!l.empty()) v.push_back(l); }
    }
    return v;
}

void ws_toggle(const std::string& id) {
    auto items = ws_items();
    auto worn = ws_worn();
    const WsItem* me = nullptr;
    for (auto& i : items) if (i.id == id) me = &i;
    if (!me) return;
    auto it = std::find(worn.begin(), worn.end(), id);
    if (it != worn.end()) worn.erase(it);
    else {
        for (size_t k = worn.size(); k-- > 0;) for (auto& i : items) if (i.id == worn[k] && i.slot == me->slot) { worn.erase(worn.begin() + k); break; }
        worn.push_back(id);
    }
    std::string sel, cfg;
    for (auto& w : worn) {
        for (auto& i : items) if (i.id == w) {
            sel += w + "\n";
            char line[512];
            snprintf(line, sizeof line, "%s\t%s\t%s\t%g\t%g\t%g\t%g\t%06X\t%g\t%g\t%g\n", w.c_str(), w.c_str(), i.slot.c_str(), i.off[0], i.off[1], i.off[2], i.sc, i.color & 0xFFFFFF, i.rot[0], i.rot[1], i.rot[2]);
            cfg += line;
        }
    }
    if (FILE* f = fopen((g_mapsDir + "/../wardrobe.sel").c_str(), "w")) { fputs(sel.c_str(), f); fclose(f); }
    if (FILE* f = fopen((g_mapsDir + "/../wardrobe.cfg").c_str(), "w")) { fputs(cfg.c_str(), f); fclose(f); }
    logf_("гардероб: %s %s", it != worn.end() ? "снят" : "надет", id.c_str());
}

/** Тексты внутри копии: первый — название, второй — подпись, остальные пустые. */
void ws_texts(void* go, const std::string& name, const std::string& sub) {
    pm_init();
    if (!F.get_comps_children) return;
    int idx = 0;
    for (int kind = 0; kind < 2; ++kind) {
        void* t = kind == 0 ? PM.tText : PM.tTmp; void* m = kind == 0 ? PM.setText : PM.setTmp;
        if (!t || !m) continue;
        bool inc = true; void* a[2] = {t, &inc};
        void* arr = inv(F.get_comps_children, go, a);
        if (!arr) continue;
        uintptr_t n = arr_len(arr);
        for (uintptr_t i = 0; i < n && i < 8; ++i) {
            void* c = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!c) continue;
            void* b[1] = {bearite_il2.string_new(idx == 0 ? name.c_str() : idx == 1 ? sub.c_str() : "")};
            inv(m, c, b); ++idx;
        }
    }
}

void ws_kill_comps(void* go, const char* cls) {
    void* t = type_of("", cls);
    if (!t || !F.get_comps_children || !F.destroy_imm) return;
    bool inc = true; void* a[2] = {t, &inc};
    void* arr = inv(F.get_comps_children, go, a);
    if (!arr) return;
    std::vector<void*> list; uintptr_t n = arr_len(arr);
    for (uintptr_t i = 0; i < n && i < 16; ++i) if (void* c = *(void**)arr_elem(arr, sizeof(void*), i)) list.push_back(c);
    for (void* c : list) { void* da[1] = {c}; inv(F.destroy_imm, nullptr, da); }
}

void ws_set_active(void* go, bool on) { if (go && F.set_active) { void* sa[1] = {&on}; inv(F.set_active, go, sa); } }

/** Выключает у копии ячейки замок, значок экипировки и т.п. (на любой глубине); имена потомков пишем в лог один раз. */
void ws_clean_walk(void* tr, int depth, std::string& names) {
    int n = tr_children(tr);
    for (int i = 0; i < n && i < 24; ++i) {
        void* c = tr_child(tr, i);
        void* cg = c && F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
        if (!cg) continue;
        std::string nm = name_of(c), low = nm;
        for (char& ch : low) ch = (char)tolower((unsigned char)ch);
        names += std::string(depth * 2, ' ') + nm + " | ";
        bool bad = false;
        for (const char* k : {"lock", "equipped", "shine", "new", "padlock", "selected", "burst", "sunburst", "ray", "preview", "placeholder"})
            if (low.find(k) != std::string::npos) bad = true;
        if (bad) { ws_set_active(cg, false); continue; }
        if (depth < 3) ws_clean_walk(c, depth + 1, names);
    }
}

void ws_clean_cell(void* go) {
    void* tr = inv(F.go_transform, go);
    std::string names;
    ws_clean_walk(tr, 0, names);
    if (!g_wsLogged) { g_wsLogged = true; logf_("ячейка гардероба: потомки [%s]", names.c_str()); }
}

void ws_set_sprite(void* iconGo, const char* texId);

/** Картинка вещи в карточке: ico_<id> из архива кладём в RawImage/Image карточки; нет картинки — родное превью прячем. */
void ws_cell_icon(void* go, const std::string& id) {
    static void* kRaw = bearite_find_class("UnityEngine.UI", "RawImage");
    static void* tRaw = type_of("UnityEngine.UI", "RawImage");
    static void* setTex = kRaw ? bearite_il2.class_get_method_from_name(kRaw, "set_texture", 1) : nullptr;
    static void* setCol = nullptr; static void* gColor = nullptr;
    if (!F.get_comps_children || !tRaw) return;
    std::string texId = id == "_refresh" ? std::string("_refresh") : "ico_" + id;
    std::vector<unsigned char> head;
    bool have = read_file(g_mapsDir + "/textures/" + texId + ".tex", head) && head.size() > 8;
    bool inc = true; void* a[2] = {tRaw, &inc};
    void* arr = inv(F.get_comps_children, go, a);
    uintptr_t n = arr ? arr_len(arr) : 0;
    void* pick = nullptr;
    std::string seen;
    for (uintptr_t i = 0; i < n && i < 12; ++i) {
        void* c = *(void**)arr_elem(arr, sizeof(void*), i);
        void* cg = c && F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
        if (!cg) continue;
        std::string nm = name_of(cg), low = nm;
        for (char& ch : low) ch = (char)tolower((unsigned char)ch);
        seen += nm + " | ";
        bool bg = low.find("back") != std::string::npos || low.find("frame") != std::string::npos || low.find("border") != std::string::npos;
        if (!pick && !bg) pick = c;
    }
    static bool logged = false;
    if (!logged) { logged = true; logf_("ячейка гардероба: RawImage [%s]", seen.c_str()); }
    if (!pick) return;
    void* pg = inv(F.get_gameobject, pick);
    if (have && setTex) {
        if (void* tex = make_texture(texId.c_str())) { void* sa[1] = {tex}; inv(setTex, pick, sa); ws_set_active(pg, true); }
    } else ws_set_active(pg, false);
}

void ws_neutralize(void* go) {
    static void* kBtn = bearite_find_class("UnityEngine.UI", "Button");
    static void* getOn = kBtn ? bearite_il2.class_get_method_from_name(kBtn, "get_onClick", 0) : nullptr;
    static void* setOn = kBtn ? bearite_il2.class_get_method_from_name(kBtn, "set_onClick", 1) : nullptr;
    void* b = ws_button(go);
    if (!b || !getOn || !setOn || !obj_new) return;
    void* ev = inv(getOn, b); if (!ev) return;
    void* k = obj_class(ev); void* ctor = k ? bearite_il2.class_get_method_from_name(k, ".ctor", 0) : nullptr;
    if (!ctor) return;
    void* ne = obj_new(k); if (!ne) return;
    inv(ctor, ne); void* a[1] = {ne}; inv(setOn, b, a);
}

void ws_set_sprite(void* iconGo, const char* texId) {
    void* tImg = type_of("UnityEngine.UI", "Image");
    void* imgK = bearite_find_class("UnityEngine.UI", "Image");
    void* spK = bearite_find_class("UnityEngine", "Sprite");
    if (!tImg || !imgK || !spK || !F.get_comps_children) return;
    std::vector<unsigned char> head;
    if (!read_file(g_mapsDir + std::string("/textures/") + texId + ".tex", head) || head.size() < 8) { logf_("гардероб: нет иконки %s", texId); return; }
    int w = 0, h = 0; memcpy(&w, head.data(), 4); memcpy(&h, head.data() + 4, 4);
    void* tex = make_texture(texId);
    void* create = find_method_types(spK, "Create", {"Texture2D", "Rect", "Vector2"});
    void* setSprite = bearite_il2.class_get_method_from_name(imgK, "set_sprite", 1);
    void* setAspect = bearite_il2.class_get_method_from_name(imgK, "set_preserveAspect", 1);
    if (!tex || !create || !setSprite) { logf_("гардероб: не создать спрайт иконки"); return; }
    float rect[4] = {0, 0, (float)w, (float)h}, pivot[2] = {0.5f, 0.5f};
    void* ca[3] = {tex, rect, pivot};
    void* sprite = inv(create, nullptr, ca);
    if (!sprite) return;
    bool inc = true; void* ta[2] = {tImg, &inc};
    void* arr = inv(F.get_comps_children, iconGo, ta);
    if (!arr || !arr_len(arr)) return;
    void* img = *(void**)arr_elem(arr, sizeof(void*), 0);
    void* sa[1] = {sprite}; inv(setSprite, img, sa);
    if (setAspect) { uint8_t on = 1; void* aa[1] = {&on}; inv(setAspect, img, aa); }
}

struct WsBtns { void *help = nullptr, *exitB = nullptr, *undo = nullptr, *mine = nullptr, *tmpl = nullptr, *random = nullptr, *refresh = nullptr; std::vector<void*> tabs, cells, origs; };

void ws_collect(WsBtns& o) {
    pm_init();
    void* arr = find_objects(PM.tButton);
    if (!arr) return;
    uintptr_t n = arr_len(arr);
    for (uintptr_t i = 0; i < n && i < 500; ++i) {
        void* c = *(void**)arr_elem(arr, sizeof(void*), i);
        void* go = c && F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
        if (!go) continue;
        std::string nm = name_of(go);
        if (nm == "Help") o.help = go;
        else if (nm == "BeariteWardrobeBtn") o.mine = go;
        else if (nm == "Undo") o.undo = go;
        else if (nm == "Random") o.random = go;
        else if (nm == "BeariteRefreshBtn") o.refresh = go;
        else if (nm == "Exit" && !o.exitB) o.exitB = go;
        else if (nm.rfind("BeariteCell_", 0) == 0) o.cells.push_back(go);
        else if (nm.rfind("cosmetic_", 0) == 0) { o.origs.push_back(go); if (!o.tmpl) o.tmpl = go; }
        else if (nm.size() > 12 && nm.compare(nm.size() - 12, 12, " Subcategory") == 0) o.tabs.push_back(go);
        else if (nm.size() > 9 && nm.compare(nm.size() - 9, 9, " Category") == 0) o.tabs.push_back(go);
    }
    if (!o.tmpl) {   // родные ячейки спрятаны: образцом служит любая из спрятанных, пока жива
        for (uintptr_t h : g_wsHidden) {
            void* go = h ? target(h) : nullptr;
            if (go && ws_alive(go)) { o.tmpl = go; break; }
        }
    }
}

void ws_make_btn(WsBtns& b) {
    if (!b.help || !b.exitB || !F.instantiate_parent || !F.get_parent) return;
    void* htr = inv(F.go_transform, b.help); void* etr = inv(F.go_transform, b.exitB);
    void* parent = htr ? inv(F.get_parent, htr) : nullptr;
    if (!htr || !etr || !parent) return;
    float hp[3] = {0}, ep[3] = {0};
    if (void* pv = inv(F.get_position, htr)) memcpy(hp, obj_unbox(pv), sizeof hp);
    if (void* pv = inv(F.get_position, etr)) memcpy(ep, obj_unbox(pv), sizeof ep);
    float step = ep[1] - hp[1];
    if (fabsf(step) < 1.f) { logf_("гардероб: шаг между «Exit» и «Help» не определён"); return; }
    void* a[2] = {b.help, parent};
    void* clone = inv(F.instantiate_parent, nullptr, a);
    void* ctr = clone ? inv(F.go_transform, clone) : nullptr;
    if (!ctr) return;
    if (F.set_name) { void* nb[1] = {bearite_il2.string_new("BeariteWardrobeBtn")}; inv(F.set_name, clone, nb); }
    if (PM.sibGet && PM.sibSet) { void* si = inv(PM.sibGet, htr); if (si) { int idx = *(const int*)obj_unbox(si) + 1; void* sa[1] = {&idx}; inv(PM.sibSet, ctr, sa); } }
    V3 np{hp[0], hp[1] - step, hp[2]};
    void* pa[1] = {&np}; inv(F.set_position, ctr, pa);
    ws_kill_comps(clone, "TranslateUI");
    ws_neutralize(clone);
    // «?» внутри копии прячем, на его место — значок из кнопки «Undo» (у неё есть дочерний Image), в него кладём вешалку
    int n = tr_children(ctr);
    for (int i = 0; i < n; ++i) if (void* c = tr_child(ctr, i)) if (void* cg = F.get_gameobject ? inv(F.get_gameobject, c) : nullptr) ws_set_active(cg, false);
    bool iconOk = false;
    if (b.undo) {
        void* utr = inv(F.go_transform, b.undo);
        for (int i = 0, m = tr_children(utr); i < m; ++i) {
            void* c = tr_child(utr, i);
            if (!c || name_of(c) != "Image") continue;
            void* cg = F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
            if (!cg) continue;
            void* ia[2] = {cg, ctr};
            void* icon = inv(F.instantiate_parent, nullptr, ia);
            if (icon) {
                ws_set_active(icon, true); ws_set_sprite(icon, "_hanger"); iconOk = true;
                if (void* itr = inv(F.go_transform, icon)) {   // значок Undo маленький — увеличиваем
                    static void* mLS = nullptr;
                    if (!mLS) if (void* trk = bearite_find_class("UnityEngine", "Transform")) mLS = bearite_il2.class_get_method_from_name(trk, "set_localScale", 1);
                    float sc[3] = {2.2f, 2.2f, 2.2f}; void* sa[1] = {sc};
                    if (mLS) inv(mLS, itr, sa);
                }
            }
            break;
        }
    }
    ws_set_active(clone, true);
    logf_("гардероб: кнопка-вешалка создана (%.0f; %.0f), шаг %.0f, иконка %d", np.x, np.y, step, iconOk);
}

bool g_wsSyncing = false;
std::string g_wsCat = "Head Category", g_wsSub = "Hat Subcategory";

/** Какие слоты показывает выбранная вкладка гардероба игры. */
bool ws_allowed(const std::string& slot) {
    const std::string& t = g_wsSub;
    auto is = [&](const char* k) { return t == k; };
    if (is("Hat Subcategory")) return slot == "head";
    if (is("Mask Subcategory") || is("Eyes Subcategory")) return slot == "face";
    if (is("Accessory Subcategory")) return slot == "back";
    if (is("Clothing Subcategory")) return slot == "body";
    if (is("Hands Feet Subcategory")) return slot.rfind("hand", 0) == 0 || slot.rfind("foot", 0) == 0;
    return false;
}

void ws_hide_originals() {
    void* arr = find_objects(PM.tButton);
    for (uintptr_t i = 0, n = arr ? arr_len(arr) : 0; i < n && i < 500; ++i) {
        void* c = *(void**)arr_elem(arr, sizeof(void*), i);
        void* go = c && F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
        if (!go) continue;
        if (name_of(go).rfind("cosmetic_", 0) == 0) {
            if (g_wsHidden.size() < 400) g_wsHidden.push_back(gch_new(go, 0));
            ws_set_active(go, false);
        }
    }
}

void ws_destroy_cells() {
    WsBtns b; ws_collect(b);
    for (void* go : b.cells) if (F.destroy_imm) { void* da[1] = {go}; bool ok = false; inv(F.destroy_imm, nullptr, da, &ok); }
    g_ws.erase(std::remove_if(g_ws.begin(), g_ws.end(), [](const WsPoll& p) { if (p.kind == 1 && p.h) gch_free(p.h); return p.kind == 1; }), g_ws.end());
}

void ws_refresh_labels() {
    WsBtns b; ws_collect(b);
    auto items = ws_items(); auto worn = ws_worn();
    for (void* go : b.cells) {
        std::string nm = name_of(go);
        std::string id = nm.substr(12);
        if (id == "_empty") continue;
        if (id == "_refresh") { ws_texts(go, "Обновить список", g_wsSyncing ? "Обновляю…" : "из релиза"); continue; }
        for (auto& i : items) if (i.id == id) ws_texts(go, i.name, std::find(worn.begin(), worn.end(), id) != worn.end() ? "Надето" : "Бесплатно");
    }
}

/** Пустая вкладка: ни одной карточки, только надпись «Здесь пока пусто» по центру панели. */
void ws_keep_text_walk(void* tr, const std::vector<void*>& keep, int depth) {
    int n = tr_children(tr);
    for (int i = 0; i < n && i < 24; ++i) {
        void* c = tr_child(tr, i);
        void* cg = c && F.get_gameobject ? inv(F.get_gameobject, c) : nullptr;
        if (!cg) continue;
        bool has = false;
        for (void* k : keep) { void* kt = inv(F.go_transform, k); for (void* t = kt; t && !has; t = inv(F.get_parent, t)) { if (t == c) has = true; if (t == tr) break; } if (has) break; }
        if (!has) ws_set_active(cg, false);
        else if (depth < 4) ws_keep_text_walk(c, keep, depth + 1);
    }
}
void ws_show_empty(void* tmpl, void* gridParent) {
    // панель выбора: поднимаемся от сетки до «Item Selection Panel» (не больше 6 уровней)
    void* panel = gridParent;
    for (int i = 0; i < 6 && panel; ++i) {
        void* g = F.get_gameobject ? inv(F.get_gameobject, panel) : nullptr;
        if (g && name_of(g) == "Item Selection Panel") break;
        panel = inv(F.get_parent, panel);
    }
    if (!panel) panel = gridParent;
    void* a[2] = {tmpl, panel};
    void* clone = inv(F.instantiate_parent, nullptr, a);
    if (!clone) return;
    if (F.set_name) { void* nb[1] = {bearite_il2.string_new("BeariteCell__empty")}; inv(F.set_name, clone, nb); }
    ws_kill_comps(clone, "CosmeticDisplayer");
    ws_kill_comps(clone, "TranslateUI");
    ws_neutralize(clone);
    ws_texts(clone, "Здесь пока пусто", "");
    // оставляем только объекты с текстом, фон и картинки гасим
    std::vector<void*> keep;
    pm_init();
    for (int kind = 0; kind < 2; ++kind) {
        void* t = kind == 0 ? PM.tText : PM.tTmp;
        if (!t || !F.get_comps_children) continue;
        bool inc = true; void* ca[2] = {t, &inc};
        void* arr = inv(F.get_comps_children, clone, ca);
        for (uintptr_t i = 0, n = arr ? arr_len(arr) : 0; i < n && i < 8; ++i)
            if (void* c = *(void**)arr_elem(arr, sizeof(void*), i)) if (void* cg = inv(F.get_gameobject, c)) keep.push_back(cg);
    }
    if (void* ctr = inv(F.go_transform, clone)) ws_keep_text_walk(ctr, keep, 0);
    if (void* ti = type_of("UnityEngine.UI", "Image")) if (F.get_comps_children && F.destroy_imm) {
        bool inc = false; void* ia[2] = {ti, &inc};
        if (void* arr = inv(F.get_comps_children, clone, ia))
            for (uintptr_t i = 0, n = arr_len(arr); i < n && i < 4; ++i) if (void* c = *(void**)arr_elem(arr, sizeof(void*), i)) { void* da[1] = {c}; inv(F.destroy_imm, nullptr, da); }
    }
    if (void* pg = F.get_gameobject ? inv(F.get_gameobject, panel) : nullptr) (void)pg;
    void* ptr = panel, *ctr = inv(F.go_transform, clone);
    if (void* pv = F.get_position ? inv(F.get_position, ptr) : nullptr) { V3 np = *(V3*)obj_unbox(pv); void* pa[1] = {&np}; inv(F.set_position, ctr, pa); }
    ws_set_active(clone, true);
}

/** Пересобирает наши ячейки под выбранную вкладку; если подходящих нет — одна ячейка «Пусто». */
void ws_rebuild() {
    ws_destroy_cells();
    WsBtns b; ws_collect(b);
    if (!b.tmpl) { logf_("гардероб: нет ячейки-образца"); return; }
    void* ttr = inv(F.go_transform, b.tmpl);
    void* parent = ttr ? inv(F.get_parent, ttr) : nullptr;
    if (!parent) return;
    std::vector<std::string> ids;
    for (auto& it : ws_items()) if (ws_allowed(it.slot)) ids.push_back(it.id);
    if (ids.empty()) {
        ws_hide_originals();
        ws_show_empty(b.tmpl, parent);
        logf_("гардероб: «%s» → пусто", g_wsSub.c_str());
        return;
    }
    int made = 0;
    for (auto& id : ids) {
        void* a[2] = {b.tmpl, parent};
        void* clone = inv(F.instantiate_parent, nullptr, a);
        if (!clone) continue;
        if (F.set_name) { void* nb[1] = {bearite_il2.string_new(("BeariteCell_" + id).c_str())}; inv(F.set_name, clone, nb); }
        ws_kill_comps(clone, "CosmeticDisplayer");
        ws_kill_comps(clone, "TranslateUI");
        ws_neutralize(clone);
        ws_clean_cell(clone);
        if (id != "_refresh" && id != "_empty") ws_cell_icon(clone, id);
        else ws_cell_icon(clone, id);   // нет картинки — родное превью прячем
        ws_set_active(clone, true);
        ++made;
    }
    ws_hide_originals();
    ws_refresh_labels();
    logf_("гардероб: «%s» → ячеек %d", g_wsSub.c_str(), made);
}

/** Нажатие на родную вкладку: заставляем игру перерисовать её сетку (вызов onClick). */
void ws_click_tab(const std::string& name) {
    static void* kBtn = bearite_find_class("UnityEngine.UI", "Button");
    static void* getOn = kBtn ? bearite_il2.class_get_method_from_name(kBtn, "get_onClick", 0) : nullptr;
    static void* kUE = bearite_find_class("UnityEngine.Events", "UnityEvent");
    static void* invoke = kUE ? bearite_il2.class_get_method_from_name(kUE, "Invoke", 0) : nullptr;
    if (!getOn || !invoke) return;
    WsBtns b; ws_collect(b);
    for (void* go : b.tabs) if (name_of(go) == name) {
        void* bc = ws_button(go); void* ev = bc ? inv(getOn, bc) : nullptr;
        if (ev) inv(invoke, ev);
        return;
    }
}

void ws_request_sync() {
    if (g_wsSyncing) return;
    g_wsSyncing = true;
    if (FILE* f = fopen((g_mapsDir + "/_wardsync").c_str(), "w")) { fputs("1", f); fclose(f); }
    if (g_wsMode) ws_refresh_labels();
}

/** Кнопка «Обновить» рядом с «Случайный»: копия «Random» в той же группе кнопок, на её месте слева. */
void ws_make_refresh(WsBtns& b) {
    if (!b.random || !F.instantiate_parent || !F.get_parent) return;
    void* rtr = inv(F.go_transform, b.random);
    void* parent = rtr ? inv(F.get_parent, rtr) : nullptr;
    if (!parent) return;
    void* a[2] = {b.random, parent};
    void* clone = inv(F.instantiate_parent, nullptr, a);
    void* ctr = clone ? inv(F.go_transform, clone) : nullptr;
    if (!ctr) return;
    if (F.set_name) { void* nb[1] = {bearite_il2.string_new("BeariteRefreshBtn")}; inv(F.set_name, clone, nb); }
    if (PM.sibGet && PM.sibSet) { void* si = inv(PM.sibGet, rtr); if (si) { int idx = *(const int*)obj_unbox(si); void* sa[1] = {&idx}; inv(PM.sibSet, ctr, sa); } }
    ws_kill_comps(clone, "TranslateUI");
    ws_neutralize(clone);
    ws_texts(clone, "Обновить", "");
    for (int i = 0, n = tr_children(ctr); i < n; ++i) {
        void* c = tr_child(ctr, i);
        if (c && name_of(c) == "Image") if (void* cg = F.get_gameobject ? inv(F.get_gameobject, c) : nullptr) ws_set_sprite(cg, "_refresh");
    }
    ws_set_active(clone, true);
    logf_("гардероб: кнопка «Обновить» создана");
}

void ws_exit_mode() {
    if (!g_wsMode) return;
    g_wsMode = false;
    ws_destroy_cells();
    for (uintptr_t h : g_wsHidden) { void* go = target(h); if (ws_alive(go)) ws_set_active(go, true); gch_free(h); }
    g_wsHidden.clear();
    ws_click_tab(g_wsSub);   // игра заново наполняет сетку своими предметами
    logf_("гардероб: обычные предметы игры возвращены");
}

void ws_enter_mode() {
    g_wsMode = true;
    ws_rebuild();
}

void ws_poll_register(const std::string& name, void* go, int kind) {
    for (auto& p : g_ws) if (p.h && target(p.h) == go) return;
    WsPoll p; p.h = gch_new(go, 0); p.kind = kind; p.id = name; g_ws.push_back(p);
}

void ws_tick(long long now) {
    if (g_pmOpen) return;
    static bool ready = false;
    if (now - g_wsLast < (g_wsMode ? 600 : (g_studioOn && !ready ? 40 : 1000))) return;
    g_wsLast = now;
    if (!g_studioOn) { ready = false; if (g_wsMode) ws_exit_mode(); return; }
    WsBtns b; ws_collect(b);
    if (!b.mine && b.help && b.exitB && b.undo) { ws_make_btn(b); ws_collect(b); }
    if (b.mine) ws_poll_register("", b.mine, 0);
    if (!b.refresh && b.random) { ws_make_refresh(b); ws_collect(b); }
    if (b.refresh) ws_poll_register("", b.refresh, 3);
    ready = b.mine && b.refresh;
    if (g_wsMode) {
        for (void* go : b.cells) ws_poll_register(name_of(go).substr(12), go, 1);
        for (void* go : b.tabs) ws_poll_register(name_of(go), go, 2);
        for (void* go : b.origs) {   // игра может заново показать свои ячейки после смены вкладки
            if (g_wsHidden.size() < 400) g_wsHidden.push_back(gch_new(go, 0));
            ws_set_active(go, false);
        }
    }
    if (g_wsSyncing) {
        std::string done = g_mapsDir + "/_wardsync_done";
        struct stat st{};
        if (stat(done.c_str(), &st) == 0) { remove(done.c_str()); g_wsSyncing = false; if (g_wsMode) ws_rebuild(); }
    }
}

void ws_poll() {
    static void* kSel = bearite_find_class("UnityEngine.UI", "Selectable");
    static void* isPressed = kSel ? bearite_il2.class_get_method_from_name(kSel, "IsPressed", 0) : nullptr;
    if (!isPressed || g_ws.empty()) return;
    int click = -1;
    for (size_t i = 0; i < g_ws.size(); ++i) {
        auto& p = g_ws[i];
        void* go = p.h ? target(p.h) : nullptr;
        if (!go || !ws_alive(go)) { p.pressed = false; continue; }
        void* bc = ws_button(go);
        if (!bc) continue;
        void* r = inv(isPressed, bc);
        bool now = r && *(const bool*)obj_unbox(r);
        if (p.pressed && !now && click < 0) click = (int)i;
        p.pressed = now;
    }
    if (click < 0) return;
    WsPoll p = g_ws[click];
    if (p.kind == 3) ws_request_sync();
    else if (p.kind == 0) { if (g_wsMode) ws_exit_mode(); else ws_enter_mode(); }
    else if (p.kind == 1) {
        if (p.id == "_refresh") ws_request_sync(); else if (p.id != "_empty") { ws_toggle(p.id); ws_refresh_labels(); }
    }
    else if (p.kind == 2 && g_wsMode) {
        if (p.id.size() > 12 && p.id.compare(p.id.size() - 12, 12, " Subcategory") == 0) g_wsSub = p.id;
        else {   // вкладка категории: у каждой своя первая подвкладка
            g_wsCat = p.id;
            g_wsSub = p.id == "Head Category" ? "Hat Subcategory" : p.id == "Body Category" ? "Clothing Subcategory" : p.id == "Shicka Category" ? "Shicka Skin Subcategory" : p.id == "Special Category" ? "Trails Subcategory" : "Saved Subcategory";
        }
        ws_rebuild();
    }
}

// ------------------------------------------------------------------ текстур-паки
// Пак — папка maps/texturepacks/<id>/ с PNG-файлами; имя файла без .png = имя текстуры в игре (регистр не важен, вложенные папки можно).
// Список включённых паков лаунчер пишет в maps/texturepacks.txt (по id в строке, первый главнее). Текстуры игры подменяются на месте
// через ImageConversion.LoadImage; если игра не даёт (текстура закрыта от чтения), материалам ставится копия из PNG.
// Если игра упала на подмене, остаётся maps/_tp_guard с именем текстуры: паки отключены, пока в лаунчере не поменяют набор.
// Файл maps/_dump_textures просит записать список всех текстур игры в maps/texture_names.txt.
struct TpState {
    bool on = false;
    std::unordered_map<std::string, std::string> files;  // имя маленькими буквами -> путь к PNG
    std::unordered_set<int> done;                         // instance id текстур, которые уже обработали
    struct Sig { int fmt, w, h, reverts; };
    std::unordered_map<int, Sig> sig;                      // что было у текстуры сразу после подмены: если потом другое — игра перезагрузила оригинал, подменяем заново
    std::map<int, std::string> failed;                    // подменить на месте не вышло: instance id -> имя
    std::map<std::string, uintptr_t> own;                 // запасной путь: готовые текстуры из PNG (gc-handle, 0 = не вышло)
    long long nextScan = 0;
    bool levelLoad = false;
    int revertedN = 0;
    long long lastRepAt = 0;                               // когда в последний раз что-то подменили
    bool loading = false;                                  // идёт загрузка уровня/сцены: подменяем всё сразу, без ограничений по времени кадра
    long long loadStart = 0, loadUntil = 0;
    int burst = 0, replaced = 0, failedN = 0, swapped = 0;
    int exportedTotal = 0;
    int alphaMerged = 0;
    int skippedFmt = 0;                                // [AUTO-TOUR]
    std::string scene;
    void *type2d = nullptr, *typeMat = nullptr;
} g_tp;
long long tp_load_start() { return g_tp.loadStart; }

std::string tp_lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

void tp_scan_dir(const std::string& dir, int depth) {
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string p = dir + "/" + n;
        struct stat st;
        if (stat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (depth < 6) tp_scan_dir(p, depth + 1); continue; }
        if (n.size() < 5 || strcasecmp(n.c_str() + n.size() - 4, ".png") != 0) continue;
        std::string key = tp_lower(n.substr(0, n.size() - 4));
        if (key == "pack") continue;                    // pack.png — значок пака, не текстура
        g_tp.files.emplace(key, p);                     // emplace не перезаписывает: пак выше в списке главнее
    }
    closedir(d);
}

void tp_init() {
    g_tp.on = false;
    g_tp.files.clear();
    std::string guard = g_mapsDir + "/_tp_guard";
    std::vector<unsigned char> raw;
    if (!read_file(g_mapsDir + "/texturepacks.txt", raw)) return;
    if (access(guard.c_str(), F_OK) == 0) {
        std::vector<unsigned char> gv;
        std::string what = read_file(guard, gv) ? std::string((const char*)gv.data(), gv.size()) : std::string("?");
        // Файл-страховка остаётся и когда игру просто закрыли (смахнули из списка недавних) посреди подмены, не только при падении.
        // Поэтому с первого раза не отключаем: пробуем ещё раз, а если снова остановились на той же текстуре — тогда это она, отключаем.
        std::string seenPath = g_mapsDir + "/_tp_guard_seen";
        std::vector<unsigned char> sv;
        std::string seen = read_file(seenPath, sv) ? std::string((const char*)sv.data(), sv.size()) : std::string();
        if (seen == what) {
            logf_("текстур-паки отключены: игра дважды подряд остановилась на текстуре «%s». Поменяй набор паков в лаунчере, чтобы попробовать снова", what.c_str());
            return;
        }
        if (FILE* sf = fopen(seenPath.c_str(), "w")) { fputs(what.c_str(), sf); fclose(sf); }
        unlink(guard.c_str());
        logf_("текстур-паки: в прошлый раз игра остановилась на текстуре «%s» (возможно, её просто закрыли), пробую ещё раз; если снова остановится на ней — отключу", what.c_str());
    }
    std::string txt((const char*)raw.data(), raw.size());
    size_t pos = 0;
    int packs = 0;
    while (pos <= txt.size()) {
        size_t nl = txt.find('\n', pos);
        if (nl == std::string::npos) nl = txt.size();
        std::string id = txt.substr(pos, nl - pos);
        pos = nl + 1;
        while (!id.empty() && (id.back() == '\r' || id.back() == ' ')) id.pop_back();
        if (id.empty() || id.find('/') != std::string::npos || id.find("..") != std::string::npos) continue;
        size_t before = g_tp.files.size();
        tp_scan_dir(g_mapsDir + "/texturepacks/" + id, 0);
        logf_("текстур-пак «%s»: текстур %zu", id.c_str(), g_tp.files.size() - before);
        ++packs;
    }
    g_tp.on = packs > 0 && !g_tp.files.empty();
    logf_("текстур-паки: %s, всего имён %zu", g_tp.on ? "включены" : "выключены", g_tp.files.size());
}

/** Загружает PNG в существующую Texture2D (размер и пиксели заменяются). */
bool tp_load_png(void* tex, const std::string& path) {
    static bool inited = false;
    static void *m = nullptr, *m3 = nullptr, *isRead = nullptr, *cmp = nullptr, *apply2 = nullptr, *getFmt = nullptr, *getW2 = nullptr, *getH2 = nullptr;
    static bool compressOk = true;
    static int compLogged = 0, compFail = 0, compDone = 0;
    if (!inited) {
        inited = true;
        m = F.image_conv ? find_method_types(F.image_conv, "LoadImage", {"Texture2D", "Byte[]"}) : nullptr;
        m3 = F.image_conv ? find_method_types(F.image_conv, "LoadImage", {"Texture2D", "Byte[]", "Boolean"}) : nullptr;   // markNonReadable
        isRead = sc_method(bearite_find_class("UnityEngine", "Texture"), "get_isReadable", 0);
        cmp = F.tex2d ? sc_method(F.tex2d, "Compress", 1) : nullptr;
        apply2 = F.tex2d ? find_method_types(F.tex2d, "Apply", {"Boolean", "Boolean"}) : nullptr;
        getFmt = F.tex2d ? sc_method(F.tex2d, "get_format", 0) : nullptr;
        getW2 = sc_method(bearite_find_class("UnityEngine", "Texture"), "get_width", 0);
        getH2 = sc_method(bearite_find_class("UnityEngine", "Texture"), "get_height", 0);
        logf_("текстур-паки: LoadImage с отказом от копии в памяти=%d, isReadable=%d, пересжатие: Compress=%d Apply=%d format=%d", m3 != nullptr, isRead != nullptr, cmp != nullptr, apply2 != nullptr, getFmt != nullptr);
    }
    if ((!m && !m3) || !tex) return false;
    std::vector<unsigned char> png;
    if (!read_file(path, png)) return false;
    void* arr = byte_array(png.data(), png.size());
    if (!arr) return false;
    bool ok = false;
    void* r = nullptr;
    bool origReadable = true;
    bool wantComp = false;   // пересжатие (Texture2D.Compress) на этом устройстве не работает: формат остаётся ARGB32 — убрано
    if (m3 && isRead) {
        // Раньше LoadImage делал каждую текстуру читаемой: в памяти оставалась лишняя несжатая копия (вдвое больше). Теперь читаемость остаётся как была у оригинала.
        void* rv = inv(isRead, tex);
        origReadable = rv && *(const uint8_t*)obj_unbox(rv);
        uint8_t nonRead = (origReadable || wantComp) ? 0 : 1;   // для пересжатия текстура на время должна быть читаемой
        void* a3[3] = {tex, arr, &nonRead};
        r = inv(m3, nullptr, a3, &ok);
    } else {
        void* a[2] = {tex, arr};
        r = inv(m, nullptr, a, &ok);
        wantComp = false;
    }
    bool loaded = ok && r && *(const uint8_t*)obj_unbox(r) != 0;
    return loaded;
}

/** Запасной путь: новая Texture2D из PNG, живёт всю игру. */
void* tp_own_texture(const std::string& key) {
    auto it = g_tp.own.find(key);
    if (it != g_tp.own.end()) return it->second ? target(it->second) : nullptr;
    void* tex = nullptr;
    auto f = g_tp.files.find(key);
    void* c2 = F.tex2d ? find_method_types(F.tex2d, ".ctor", {"Int32", "Int32"}) : nullptr;
    if (f != g_tp.files.end() && c2 && obj_new) {
        tex = obj_new(F.tex2d);
        int w = 2, h = 2;
        bool ok = false;
        void* a[2] = {&w, &h};
        inv(c2, tex, a, &ok);
        if (!ok || !tp_load_png(tex, f->second)) tex = nullptr;
        if (tex && F.set_hideflags) { int hf = 61; void* ha[1] = {&hf}; inv(F.set_hideflags, tex, ha); }
    }
    g_tp.own[key] = tex ? gch_new(tex, 0) : 0;
    return tex;
}

/** Материалы, у которых главная текстура не поддалась замене на месте, получают копию из PNG. */
void tp_materials() {
    if (g_tp.failed.empty() || !F.find_all || !F.mat_get_main_tex || !F.set_main_tex) return;
    if (!g_tp.typeMat) g_tp.typeMat = type_of("UnityEngine", "Material");
    if (!g_tp.typeMat) return;
    void* a[1] = {g_tp.typeMat};
    void* arr = inv(F.find_all, nullptr, a);
    if (!arr) return;
    uintptr_t n = arr_len(arr);
    if (n > 50000) n = 50000;
    for (uintptr_t i = 0; i < n; ++i) {
        void* mat = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!mat || !(mat_has(mat, "_MainTex") || mat_has(mat, "_BaseMap"))) continue;
        void* t = inv(F.mat_get_main_tex, mat);
        if (!t) continue;
        auto f = g_tp.failed.find(inst_id(t));
        if (f == g_tp.failed.end()) continue;
        void* ot = tp_own_texture(tp_lower(f->second));
        if (!ot) continue;
        void* sa[1] = {ot};
        inv(F.set_main_tex, mat, sa);
        ++g_tp.swapped;
    }
}

// Спрайт-атласы на Android бывают в ETC1 с прозрачностью в ОТДЕЛЬНОЙ текстуре (Sprite.associatedAlphaSplitTexture): в самой текстуре альфы нет,
// и обычная выгрузка даёт чёрный фон. Карта: instance id основной текстуры -> текстура прозрачности (альфа лежит в канале R).
std::unordered_map<int, void*> g_alphaOf;

void tp_build_alpha_map() {
    g_alphaOf.clear();
    static void *typeSprite = nullptr, *getTex = nullptr, *getAlpha = nullptr;
    static bool init = false;
    if (!init) {
        init = true;
        typeSprite = type_of("UnityEngine", "Sprite");
        void* sk = bearite_find_class("UnityEngine", "Sprite");
        getTex = sc_method(sk, "get_texture", 0);
        getAlpha = sc_method(sk, "get_associatedAlphaSplitTexture", 0);
        logf_("выгрузка текстур: спрайты=%d texture=%d альфа-текстура=%d", typeSprite != 0, getTex != 0, getAlpha != 0);
    }
    if (!typeSprite || !getTex || !getAlpha || !F.find_all) return;
    void* a[1] = {typeSprite};
    void* arr = inv(F.find_all, nullptr, a);
    if (!arr) return;
    uintptr_t n = arr_len(arr);
    if (n > 60000) n = 60000;
    for (uintptr_t i = 0; i < n; ++i) {
        void* sp = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!sp) continue;
        void* tx = inv(getTex, sp);
        if (!tx) continue;
        int id = inst_id(tx);
        if (!id || g_alphaOf.count(id)) continue;
        void* at = inv(getAlpha, sp);
        if (at) g_alphaOf[id] = at;
    }
}

/** Копия текстуры игры в PNG (полный размер, но не больше cap). Оригинал не трогаем: копируем через RenderTexture, поэтому работает и для закрытых от чтения. */
void* tp_png_bytes(void* tex, int cap, void* alphaTex = nullptr) {
    static bool init = false;
    static void *getW, *getH, *getTmp, *getTmp4, *relTmp, *blit, *setActive, *getActive, *readPx, *encode, *ctor2, *getPx, *setPx, *getTmp5, *isSrgb;
    if (!init) {
        init = true;
        void* texK = bearite_find_class("UnityEngine", "Texture");
        void* rtK = bearite_find_class("UnityEngine", "RenderTexture");
        void* grK = bearite_find_class("UnityEngine", "Graphics");
        void* icK = bearite_find_class("UnityEngine", "ImageConversion");
        getW = sc_method(texK, "get_width", 0);
        getH = sc_method(texK, "get_height", 0);
        getTmp = rtK ? find_method_types(rtK, "GetTemporary", {"Int32", "Int32"}) : nullptr;
        getTmp4 = rtK ? find_method_types(rtK, "GetTemporary", {"Int32", "Int32", "Int32", "RenderTextureFormat"}) : nullptr;   // явно ARGB32: с альфой
        getTmp5 = rtK ? find_method_types(rtK, "GetTemporary", {"Int32", "Int32", "Int32", "RenderTextureFormat", "RenderTextureReadWrite"}) : nullptr;   // для линейных текстур
        isSrgb = sc_method(texK, "get_isDataSRGB", 0);
        logf_("выгрузка текстур: линейный буфер=%d, isDataSRGB=%d", getTmp5 != 0, isSrgb != 0);
        getPx = F.tex2d ? sc_method(F.tex2d, "GetPixels32", 0) : nullptr;
        setPx = F.tex2d ? sc_method(F.tex2d, "SetPixels32", 1) : nullptr;
        relTmp = rtK ? find_method_types(rtK, "ReleaseTemporary", {"RenderTexture"}) : nullptr;
        setActive = rtK ? find_method_types(rtK, "set_active", {"RenderTexture"}) : nullptr;
        getActive = sc_method(rtK, "get_active", 0);
        blit = grK ? find_method_types(grK, "Blit", {"Texture", "RenderTexture"}) : nullptr;
        readPx = F.tex2d ? find_method_types(F.tex2d, "ReadPixels", {"Rect", "Int32", "Int32"}) : nullptr;
        ctor2 = F.tex2d ? find_method_types(F.tex2d, ".ctor", {"Int32", "Int32"}) : nullptr;
        encode = icK ? find_method_types(icK, "EncodeToPNG", {"Texture2D"}) : nullptr;
        logf_("выгрузка текстур: w=%d h=%d tmp=%d tmp4=%d blit=%d read=%d png=%d pix32=%d/%d", getW != 0, getH != 0, getTmp != 0, getTmp4 != 0, blit != 0, readPx != 0, encode != 0, getPx != 0, setPx != 0);
    }
    if (!getW || !getH || !getTmp || !relTmp || !blit || !setActive || !getActive || !readPx || !ctor2 || !encode || !obj_new || !F.tex2d) return nullptr;
    void* wv = inv(getW, tex);
    void* hv = inv(getH, tex);
    if (!wv || !hv) return nullptr;
    int w = *(const int*)obj_unbox(wv), h = *(const int*)obj_unbox(hv);
    if (w < 4 || h < 4) return nullptr;
    int sw = w < cap ? w : cap, sh = h < cap ? h : cap;
    void* rt = nullptr;
    bool linear = false;   // нецветовые текстуры (карты света, нормали, маски): копируем без гамма-преобразования, иначе выходят тёмными/кривыми
    if (isSrgb) { void* sv = inv(isSrgb, tex); if (sv) linear = *(const unsigned char*)obj_unbox(sv) == 0; }
    if (linear && getTmp5) { int dpt = 0, fm = 0, rw = 1; void* g5[5] = {&sw, &sh, &dpt, &fm, &rw}; rt = inv(getTmp5, nullptr, g5); if (rt) { static int n = 0; if (++n <= 5) logf_("выгрузка текстур: линейная текстура, копирую без гаммы"); } }
    if (!rt && getTmp4) { int dpt = 0, fm = 0; void* g4[4] = {&sw, &sh, &dpt, &fm}; rt = inv(getTmp4, nullptr, g4); }   // RenderTextureFormat.ARGB32 = 0
    if (!rt) { void* ga[2] = {&sw, &sh}; rt = inv(getTmp, nullptr, ga); }
    if (!rt) return nullptr;
    void* ba[2] = {tex, rt};
    inv(blit, nullptr, ba);
    void* prev = inv(getActive, nullptr);
    void* sa[1] = {rt};
    inv(setActive, nullptr, sa);
    bool ok = false;
    void* t2 = obj_new(F.tex2d);
    void* bytes = nullptr;
    if (t2) {
        void* ca[2] = {&sw, &sh};
        inv(ctor2, t2, ca, &ok);
        if (ok) {
            struct { float x, y, w, h; } rc{0.f, 0.f, (float)sw, (float)sh};
            int z = 0;
            void* pa[3] = {&rc, &z, &z};
            inv(readPx, t2, pa, &ok);
            if (ok && alphaTex && getPx && setPx) {   // альфа в отдельной текстуре (канал R): читаем её тем же способом и переносим в A
                void* ba2[2] = {alphaTex, rt};
                inv(blit, nullptr, ba2);
                void* t3 = obj_new(F.tex2d);
                bool ok3 = false;
                if (t3) {
                    void* c3[2] = {&sw, &sh};
                    inv(ctor2, t3, c3, &ok3);
                    if (ok3) { void* p3[3] = {&rc, &z, &z}; inv(readPx, t3, p3, &ok3); }
                }
                if (ok3) {
                    void* arrA = inv(getPx, t2);
                    void* arrB = inv(getPx, t3);
                    uintptr_t cnt = arrA ? arr_len(arrA) : 0;
                    if (arrA && arrB && cnt && arr_len(arrB) == cnt) {
                        uint8_t* da = (uint8_t*)arr_elem(arrA, 4, 0);
                        const uint8_t* db = (const uint8_t*)arr_elem(arrB, 4, 0);
                        for (uintptr_t i = 0; i < cnt; ++i) da[i * 4 + 3] = db[i * 4];
                        void* sp[1] = {arrA};
                        inv(setPx, t2, sp);
                        ++g_tp.alphaMerged;
                    }
                }
                if (t3 && F.destroy) { void* d3[1] = {t3}; inv(F.destroy, nullptr, d3); }
            }
            if (ok) { void* ea[1] = {t2}; bytes = inv(encode, nullptr, ea); }
        }
    }
    void* ra[1] = {prev};
    inv(setActive, nullptr, ra);
    void* la[1] = {rt};
    inv(relTmp, nullptr, la);
    if (t2 && F.destroy) { void* da[1] = {t2}; inv(F.destroy, nullptr, da); }
    return bytes;
}

/** Выгрузка оригинала в maps/texturepacks/original/<имя>.png. Уже выгруженные не трогаем. */
bool tp_export_one(void* tex, const std::string& nm) {
    std::string dir = g_mapsDir + "/texturepacks/original";
    static bool madeDir = false;
    if (!madeDir) {
        madeDir = true;
        mkdir((g_mapsDir + "/texturepacks").c_str(), 0775);
        mkdir(dir.c_str(), 0775);
        std::string pj = dir + "/pack.json";
        if (access(pj.c_str(), F_OK) != 0) if (FILE* f = fopen(pj.c_str(), "w")) {
            fputs("{\"name\":\"Оригинальные текстуры\",\"description\":\"Выгружено из игры. Правь нужные PNG, остальные можно удалить\"}", f);
            fclose(f);
        }
    }
    std::string fn;
    for (unsigned char c : nm) fn += (c < 32 || strchr("/\\:*?\"<>|", c)) ? '_' : (char)c;
    if (fn.empty() || fn[0] == '.') return false;
    std::string path = dir + "/" + fn + ".png";
    if (access(path.c_str(), F_OK) == 0) return false;
    auto al = g_alphaOf.find(inst_id(tex));
    void* bytes = tp_png_bytes(tex, 2048, al == g_alphaOf.end() ? nullptr : al->second);
    if (!bytes) return false;
    uintptr_t n = arr_len(bytes);
    if (n < 16 || n > 40000000) return false;
    FILE* fp = fopen(path.c_str(), "wb");
    if (!fp) return false;
    fwrite(arr_elem(bytes, 1, 0), 1, n, fp);
    fclose(fp);
    return true;
}

// [AUTO-TOUR] начало. На время выгрузки отключаем то, что прячет от игры невидимое: потоковые mip-уровни текстур (иначе выгружаются
// мелкие копии «пока не видно») и occlusion culling камер. Включается только пока лежит maps/_export_textures; в обычной игре ничего не меняется.
void export_tweaks() {
    static bool statics = false;
    if (!statics) {
        statics = true;
        void* qk = bearite_find_class("UnityEngine", "QualitySettings");
        void* tk = bearite_find_class("UnityEngine", "Texture");
        void* m1 = sc_method(qk, "set_streamingMipmapsActive", 1);
        void* m2 = sc_method(tk, "set_streamingTextureForceLoadAll", 1);
        bool off = false, on = true;
        if (m1) { void* a[1] = {&off}; inv(m1, nullptr, a); }
        if (m2) { void* a[1] = {&on}; inv(m2, nullptr, a); }
        logf_("выгрузка текстур: потоковые mip-уровни выключены=%d, полная загрузка=%d", m1 != nullptr, m2 != nullptr);
    }
    static void *typeCam = nullptr, *setOcc = nullptr;
    static bool camInit = false;
    if (!camInit) {
        camInit = true;
        typeCam = type_of("UnityEngine", "Camera");
        setOcc = sc_method(bearite_find_class("UnityEngine", "Camera"), "set_useOcclusionCulling", 1);
        logf_("выгрузка текстур: occlusion culling камер %s", (typeCam && setOcc) ? "выключаю" : "недоступен");
    }
    if (!typeCam || !setOcc || !F.find_all) return;
    void* ta[1] = {typeCam};
    void* arr = inv(F.find_all, nullptr, ta);
    if (!arr) return;
    uintptr_t n = arr_len(arr);
    if (n > 64) n = 64;
    bool off = false;
    for (uintptr_t i = 0; i < n; ++i) {
        void* cam = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!cam) continue;
        void* a[1] = {&off};
        inv(setOcc, cam, a);
    }
}
// [AUTO-TOUR] конец

/** Одноканальные текстуры (шрифтовые атласы TextMeshPro в Alpha8/R8, маски): через RGBA-копию они портятся, буквы превращаются в белые блоки.
 *  Их не выгружаем и не подменяем. Формат читаем через Texture2D.format (значения TextureFormat). */
bool tp_single_channel(void* tex, int* fmtOut) {
    static bool inited = false;
    static void* getF = nullptr;
    if (!inited) { inited = true; getF = sc_method(bearite_find_class("UnityEngine", "Texture2D"), "get_format", 0); }
    if (!getF) return false;
    void* fv = inv(getF, tex);
    if (!fv) return false;
    int f = *(const int*)obj_unbox(fv);
    if (fmtOut) *fmtOut = f;
    switch (f) {
        case 1: case 9: case 15: case 18: case 26: case 41: case 42: case 62: case 63: case 77: return true;   // Alpha8 R16 RHalf RFloat BC4 EAC_R(+signed) RG16 R8 R8_SIGNED
        default: return false;
    }
}

/** Один проход по загруженным текстурам. dump=true: заодно пишет список имён. Возвращает true, если не успели всё (продолжим на следующем тике). */
bool tp_sig(void* t, int* fmt, int* w, int* h) {
    static void *gf = nullptr, *gw = nullptr, *gh = nullptr;
    static bool init = false;
    if (!init) {
        init = true;
        gf = F.tex2d ? sc_method(F.tex2d, "get_format", 0) : nullptr;
        void* texK = bearite_find_class("UnityEngine", "Texture");
        gw = sc_method(texK, "get_width", 0);
        gh = sc_method(texK, "get_height", 0);
    }
    if (!gf || !gw || !gh) return false;
    void* fv = inv(gf, t); void* wv = inv(gw, t); void* hv = inv(gh, t);
    if (!fv || !wv || !hv) return false;
    *fmt = *(const int*)obj_unbox(fv); *w = *(const int*)obj_unbox(wv); *h = *(const int*)obj_unbox(hv);
    return true;
}

bool tp_apply(bool dump, bool exportOn) {
    if (!g_tp.type2d) g_tp.type2d = type_of("UnityEngine", "Texture2D");
    if (!g_tp.type2d || !F.find_all) return false;
    if (exportOn) { export_tweaks(); tp_build_alpha_map(); }   // [AUTO-TOUR] (карта прозрачности нужна и обычной выгрузке)
    void* a[1] = {g_tp.type2d};
    void* arr = inv(F.find_all, nullptr, a);
    if (!arr) return false;
    uintptr_t n = arr_len(arr);
    if (n > 100000) n = 100000;
    static void *getW = nullptr, *getH = nullptr;
    static bool dimsInit = false;
    if (dump && !dimsInit) {
        dimsInit = true;
        void* texK = bearite_find_class("UnityEngine", "Texture");
        getW = sc_method(texK, "get_width", 0);
        getH = sc_method(texK, "get_height", 0);
    }
    std::map<std::string, std::pair<int, int>> names;   // для списка: имя -> размер
    std::string guard = g_mapsDir + "/_tp_guard";
    long long t0 = now_ms();
    int rep = 0, fail = 0, exported = 0;
    bool more = false, bulk = g_tp.loading && !exportOn;   // bulk: текстур много (загрузка сцены) — делаем всё за один проход, это одна пауза при загрузке вместо россыпи подтормаживаний в игре
    for (uintptr_t i = 0; i < n; ++i) {
        void* t = *(void**)arr_elem(arr, sizeof(void*), i);
        if (!t) continue;
        int id = inst_id(t);
        if (!id) continue;
        bool fresh = g_tp.done.find(id) == g_tp.done.end();
        if (!fresh && !dump && g_tp.on && !exportOn) {   // уже подменённая: проверяем, не вернула ли игра оригинал (формат/размер изменились)
            auto sg = g_tp.sig.find(id);
            if (sg != g_tp.sig.end() && sg->second.reverts < 6) {
                int f2, w2, h2;
                if (tp_sig(t, &f2, &w2, &h2) && (f2 != sg->second.fmt || w2 != sg->second.w || h2 != sg->second.h)) {
                    ++sg->second.reverts;
                    g_tp.done.erase(id);
                    fresh = true;
                    if (++g_tp.revertedN <= 10) logf_("текстур-паки: игра вернула оригинал текстуры (формат %d->%d, %dx%d->%dx%d), подменяю заново", sg->second.fmt, f2, sg->second.w, sg->second.h, w2, h2);
                }
            }
        }
        if (!fresh && !dump) continue;
        std::string nm = name_of(t);
        if (dump && nm != "?" && !nm.empty()) {
            int w = 0, h = 0;
            if (getW && getH) {
                void* wv = inv(getW, t);
                void* hv = inv(getH, t);
                if (wv) w = *(const int*)obj_unbox(wv);
                if (hv) h = *(const int*)obj_unbox(hv);
            }
            if (!names.count(nm) || names[nm].first < w) names[nm] = {w, h};
        }
        if (!fresh) continue;
        {   // одноканальные (шрифты, маски) не трогаем ни при выгрузке, ни при подмене
            int fmt = 0;
            if (tp_single_channel(t, &fmt)) {
                g_tp.done.insert(id);
                if (++g_tp.skippedFmt <= 8) logf_("текстуры: «%s» одноканальная (формат %d), не трогаю", nm.c_str(), fmt);
                continue;
            }
        }
        if (exportOn && nm != "?" && !nm.empty()) {   // оригинал выгружаем до подмены
            if (FILE* gf = fopen(guard.c_str(), "w")) { fputs(nm.c_str(), gf); fclose(gf); }
            if (tp_export_one(t, nm)) ++exported;
        }
        if (g_tp.on) {
            auto it = g_tp.files.find(tp_lower(nm));
            if (it != g_tp.files.end()) {
                if (FILE* gf = fopen(guard.c_str(), "w")) { fputs(nm.c_str(), gf); fclose(gf); }
                if (tp_load_png(t, it->second)) {
                    ++rep;
                    int f2, w2, h2;
                    if (tp_sig(t, &f2, &w2, &h2)) { auto& sg = g_tp.sig[id]; int rv = sg.reverts; sg = {f2, w2, h2, rv}; }
                }
                else { g_tp.failed[id] = nm; ++fail; }
            }
        }
        g_tp.done.insert(id);
        if (!bulk && rep + fail >= 6 && !exportOn) bulk = true;
        if (!dump && !bulk && now_ms() - t0 > (exportOn ? 25 : 12)) { more = true; break; }   // мало текстур — подмена по чуть-чуть (до ~12 мс за кадр)
    }
    if (g_tp.on || exportOn) { unlink(guard.c_str()); unlink((g_mapsDir + "/_tp_guard_seen").c_str()); }
    g_tp.replaced += rep;
    g_tp.failedN += fail;
    g_tp.exportedTotal += exported;   // [AUTO-TOUR]
    if (exported && g_tp.alphaMerged) logf_("выгрузка текстур: у %d текстур прозрачность взята из отдельной текстуры (спрайт-атласы)", g_tp.alphaMerged);
    if (exported) logf_("выгрузка текстур: записано %d новых PNG", exported);
    if (rep || fail) logf_("текстур-паки: заменено %d, не вышло на месте %d (всего %d и %d), проход %lld мс", rep, fail, g_tp.replaced, g_tp.failedN, now_ms() - t0);
    if (dump) {
        FILE* fp = fopen((g_mapsDir + "/texture_names.txt").c_str(), "w");
        if (fp) {
            for (auto& kv : names) fprintf(fp, "%s\t%dx%d\n", kv.first.c_str(), kv.second.first, kv.second.second);
            fclose(fp);
        }
        unlink((g_mapsDir + "/_dump_textures").c_str());
        logf_("список текстур игры записан: %zu имён (maps/texture_names.txt)", names.size());
    }
    return more;
}

/** Вызывается из update() раз в ~500 мс. После смены сцены проходим несколько раз (текстуры подгружаются не сразу), потом редко. */
// [LOAD-HOLD] Экран «Загрузка уровня» игры живёт в LevelLoader (объект «Level Transition»): когда сцена загружена, игра вызывает LevelLoader.OnLevelLoadedAndAdDisplayed,
// и экран плавно закрывается. Этот вызов откладываем, пока лаунчер подменяет текстуры нового уровня, и потом делаем его сами — игра закрывает свой же экран как обычно.
// Страховка: перед вызовом оригинала пишем maps/_ready_guard; если игра упала внутри, на следующем запуске перехват не ставится.
void (*o_lvl_ready)(void*, const void*) = nullptr;
struct ReadyHold { void* self = nullptr; const void* mi = nullptr; bool holding = false; long long since = 0; } g_rh;

void lvl_ready_call(void* self, const void* mi) {
    std::string gp = g_mapsDir + "/_ready_guard";
    if (FILE* f = fopen(gp.c_str(), "w")) { fputs("1", f); fclose(f); }
    if (o_lvl_ready) o_lvl_ready(self, mi);
    unlink(gp.c_str());
}

void h_lvl_ready(void* self, const void* mi) {
    long long now = now_ms();
    if (g_tp.on && !g_rh.holding && (now < g_tp.loadUntil || now - g_tp.lastRepAt < 1000)) {
        g_rh.self = self; g_rh.mi = mi; g_rh.holding = true; g_rh.since = now;
        logf_("экран загрузки: игра хочет его закрыть, жду, пока заменятся текстуры нового уровня");
        return;
    }
    lvl_ready_call(self, mi);
}

void level_ready_tick(long long now) {
    if (!g_rh.holding) return;
    bool quiet = now - g_tp.lastRepAt > 800;   // 0,8 с ни одной новой подмены
    bool timeout = now - g_rh.since > 12000;
    if (!(timeout || (quiet && now - g_rh.since > 300))) return;
    g_rh.holding = false;
    logf_("экран загрузки: закрываю (%s), ждал %lld мс", timeout ? "по времени" : "текстуры заменены", now - g_rh.since);
    try { lvl_ready_call(g_rh.self, g_rh.mi); } catch (...) {}
}
// [LOAD-HOLD] конец

void tp_tick(long long now) {
    static long long flagAt = 0;
    static bool dump = false, exportOn = false;
    if (now - flagAt >= 500) {   // файлы-флаги проверяем не чаще раза в полсекунды
        flagAt = now;
        dump = access((g_mapsDir + "/_dump_textures").c_str(), F_OK) == 0;
        exportOn = access((g_mapsDir + "/_export_textures").c_str(), F_OK) == 0;
    }
    if (!g_tp.on && !dump && !exportOn) return;
    if (g_scene != g_tp.scene) { g_tp.scene = g_scene; g_tp.burst = 0; g_tp.nextScan = now; g_tp.loadStart = now; g_tp.loadUntil = now + 4000; }   // сразу, без паузы: иначе на секунду видны оригинальные текстуры
    if (now < g_tp.nextScan && !dump) return;
    static const int gaps[6] = {150, 300, 600, 1500, 4000, 15000};
    g_tp.loading = now < g_tp.loadUntil;   // режим загрузки: пока игра грузит уровень (экран загрузки), подмена идёт без пауз между проходами
    int before = g_tp.replaced + g_tp.failedN;
    bool more = tp_apply(dump, exportOn);
    if (dump) dump = false;
    if (g_tp.replaced + g_tp.failedN > before) g_tp.lastRepAt = now;
    if (g_tp.loading && g_tp.replaced + g_tp.failedN > before) g_tp.loadUntil = std::min(now + 2500, g_tp.loadStart + 30000);   // пока подгружаются новые текстуры, загрузка продолжается
    if (more) g_tp.nextScan = now + (exportOn ? 100 : 50);
    else if (g_tp.loading) g_tp.nextScan = now + 100;
    else { g_tp.nextScan = now + (g_tp.burst < 6 ? gaps[g_tp.burst] : (exportOn ? 8000 : 6000)); ++g_tp.burst; }
    if (g_tp.on) tp_materials();
}

// [BTN-ICONS] Иконки вместо букв «A» и «B» на экранных кнопках. Буквы в игре — текст (TextMeshPro), а не картинки, поэтому подменой текстуры их не заменить:
// текст выключаем, а поверх кнопки кладём RawImage с картинкой из текстур-пака. Работает, только если в включённом паке есть файлы bearite_btn_a.png / bearite_btn_b.png.
struct BtnIcons {
    long long next = 0;
    bool disabled = false, guardSet = false, init = false;
    std::unordered_set<int> done, logged, seen;   // seen: надписи, которые уже смотрели и они не «A»/«B»
    void *tRaw = nullptr, *setTex = nullptr, *setRaycast = nullptr, *setParent2 = nullptr, *setEnabled = nullptr;
    void *setAMin = nullptr, *setAMax = nullptr, *setOMin = nullptr, *setOMax = nullptr, *scrW = nullptr, *scrH = nullptr, *addC = nullptr;
} g_bi;

void btn_icons_tick(long long now) {
    if (g_bi.disabled || now < g_bi.next) return;
    g_bi.next = now + 1000;   // сцены в игре сменяются и без нашего сигнала (уровни, возврат в хаб), поэтому смотрим раз в секунду; дёшево, т.к. уже просмотренные надписи пропускаем
    if (!g_tp.on) return;
    bool hasA = g_tp.files.count("bearite_btn_a") != 0, hasB = g_tp.files.count("bearite_btn_b") != 0;
    if (!hasA && !hasB) return;
    pm_init();
    std::string guard = g_mapsDir + "/_btn_guard";
    if (!g_bi.guardSet) {
        if (access(guard.c_str(), F_OK) == 0) { g_bi.disabled = true; logf_("иконки кнопок: прошлый запуск упал на этом шаге, функция выключена (удали maps/_btn_guard, чтобы включить)"); return; }
        if (FILE* f = fopen(guard.c_str(), "w")) { fputs("1", f); fclose(f); }
        g_bi.guardSet = true;
    }
    if (!g_bi.init) {
        g_bi.init = true;
        g_bi.tRaw = type_of("UnityEngine.UI", "RawImage");
        void* kRaw = bearite_find_class("UnityEngine.UI", "RawImage");
        g_bi.setTex = kRaw ? bearite_il2.class_get_method_from_name(kRaw, "set_texture", 1) : nullptr;
        g_bi.setRaycast = sc_method(bearite_find_class("UnityEngine.UI", "Graphic"), "set_raycastTarget", 1);
        void* trk = bearite_find_class("UnityEngine", "Transform");
        g_bi.setParent2 = trk ? find_method_types(trk, "SetParent", {"Transform", "Boolean"}) : nullptr;
        g_bi.setEnabled = sc_method(bearite_find_class("UnityEngine", "Behaviour"), "set_enabled", 1);
        void* rtk = bearite_find_class("UnityEngine", "RectTransform");
        g_bi.setAMin = sc_method(rtk, "set_anchorMin", 1);
        g_bi.setAMax = sc_method(rtk, "set_anchorMax", 1);
        g_bi.setOMin = sc_method(rtk, "set_offsetMin", 1);
        g_bi.setOMax = sc_method(rtk, "set_offsetMax", 1);
        void* scK = bearite_find_class("UnityEngine", "Screen");
        g_bi.scrW = sc_method(scK, "get_width", 0);
        g_bi.scrH = sc_method(scK, "get_height", 0);
        void* gk = goClass_();
        g_bi.addC = gk ? find_method_p0(gk, "AddComponent", 1, "Type") : nullptr;
        logf_("иконки кнопок: RawImage=%d texture=%d raycast=%d parent=%d enabled=%d anchors=%d/%d/%d/%d экран=%d/%d add=%d", g_bi.tRaw != 0, g_bi.setTex != 0, g_bi.setRaycast != 0, g_bi.setParent2 != 0,
              g_bi.setEnabled != 0, g_bi.setAMin != 0, g_bi.setAMax != 0, g_bi.setOMin != 0, g_bi.setOMax != 0, g_bi.scrW != 0, g_bi.scrH != 0, g_bi.addC != 0);
    }
    bool ready = g_bi.tRaw && g_bi.setTex && g_bi.setParent2 && g_bi.setEnabled && g_bi.setAMin && g_bi.setAMax && g_bi.setOMin && g_bi.setOMax && g_bi.scrW && g_bi.scrH && g_bi.addC &&
                 F.go_ctor_str && F.go_transform && F.get_transform && F.get_parent && F.get_position && F.get_gameobject && goClass_() && obj_new;
    if (!ready) { unlink(guard.c_str()); g_bi.disabled = true; logf_("иконки кнопок: нужных методов нет, функция выключена"); return; }
    void* sw = inv(g_bi.scrW, nullptr); void* sh = inv(g_bi.scrH, nullptr);
    if (!sw || !sh) return;
    float W = (float)*(const int*)obj_unbox(sw), H = (float)*(const int*)obj_unbox(sh);
    for (int kind = 0; kind < 2; ++kind) {
        void* type = kind == 0 ? PM.tTmp : PM.tText;
        void* getter = kind == 0 ? PM.getTmp : PM.getText;
        if (!type || !getter) continue;
        void* arr = find_objects(type);
        if (!arr) continue;
        uintptr_t n = arr_len(arr);
        if (n > 3000) n = 3000;
        for (uintptr_t i = 0; i < n; ++i) {
            void* c = *(void**)arr_elem(arr, sizeof(void*), i);
            if (!c) continue;
            int id = inst_id(c);
            if (g_bi.done.count(id) || g_bi.seen.count(id)) continue;
            std::string t = utf8(inv(getter, c));
            while (!t.empty() && (t.back() == ' ' || t.back() == '\n')) t.pop_back();
            if (g_scene == "credits" && t.size() <= 12 && !t.empty() && g_bi.logged.insert(-id).second && g_bi.logged.size() < 60) {   // диагностика титров: какие короткие надписи там есть и где
                void* tr0 = inv(F.get_transform, c);
                void* pv0 = tr0 ? inv(F.get_position, tr0) : nullptr;
                float p0[3] = {0, 0, 0}; if (pv0) memcpy(p0, obj_unbox(pv0), sizeof p0);
                std::string chain0; void* q0 = tr0;
                for (int d = 0; d < 5 && q0; ++d) { void* g0 = inv(F.get_gameobject, q0); chain0 += (g0 ? name_of(g0) : std::string("?")) + "<"; q0 = inv(F.get_parent, q0); }
                logf_("титры: надпись «%s» позиция %.0f,%.0f цепочка %s", t.c_str(), p0[0], p0[1], chain0.c_str());
            }
            if (t != "A" && t != "B") { g_bi.seen.insert(id); continue; }
            void* tr = inv(F.get_transform, c);
            void* pv = tr ? inv(F.get_position, tr) : nullptr;
            if (!pv) continue;
            float pos[3]; memcpy(pos, obj_unbox(pv), sizeof pos);
            void* par = inv(F.get_parent, tr);
            void* cgo = inv(F.get_gameobject, c);
            bool hudLike = pos[0] > W * 0.5f && pos[0] <= W + 1.f && pos[1] < H * 0.7f && pos[1] >= 0.f;
            if (hudLike && g_bi.logged.insert(id).second && g_bi.logged.size() <= 60) {
                std::string chain;
                void* q = tr;
                for (int d = 0; d < 6 && q; ++d) { void* g = inv(F.get_gameobject, q); chain += (g ? name_of(g) : std::string("?")) + "<"; q = inv(F.get_parent, q); }
                logf_("иконки кнопок: текст «%s» позиция %.0f,%.0f (экран %.0fx%.0f) цепочка %s", t.c_str(), pos[0], pos[1], W, H, chain.c_str());
            }
            // экранные кнопки A/B стоят справа внизу; позиция в пикселях (Screen Space Overlay), иначе не трогаем
            if (!(pos[0] > W * 0.5f && pos[0] <= W + 1.f && pos[1] < H * 0.7f && pos[1] >= 0.f)) { g_bi.seen.insert(id); continue; }
            if (!par || !cgo) continue;
            std::string key = t == "A" ? "bearite_btn_a" : "bearite_btn_b";
            void* tex = (t == "A" ? hasA : hasB) ? tp_own_texture(key) : nullptr;
            if (!tex) continue;
            void* ngo = obj_new(goClass_());
            bool ok = false;
            void* na[1] = {bearite_il2.string_new("Bearite/btnIcon")};
            inv(F.go_ctor_str, ngo, na, &ok);
            if (!ok) continue;
            void* ra[1] = {g_bi.tRaw};
            void* raw = inv(g_bi.addC, ngo, ra);
            if (!raw) continue;
            void* ntr = inv(F.go_transform, ngo);
            if (!ntr) continue;
            uint8_t keep = 0; void* sp[2] = {par, &keep};
            inv(g_bi.setParent2, ntr, sp);
            float amin[2] = {0.2f, 0.2f}, amax[2] = {0.8f, 0.8f}, zero[2] = {0.f, 0.f};
            void* rtr = inv(F.get_transform, raw);
            if (rtr) {
                void* a1[1] = {amin}; inv(g_bi.setAMin, rtr, a1);
                void* a2[1] = {amax}; inv(g_bi.setAMax, rtr, a2);
                void* a3[1] = {zero}; inv(g_bi.setOMin, rtr, a3);
                void* a4[1] = {zero}; inv(g_bi.setOMax, rtr, a4);
            }
            void* ta[1] = {tex}; inv(g_bi.setTex, raw, ta);
            if (g_bi.setRaycast) { uint8_t off = 0; void* ba[1] = {&off}; inv(g_bi.setRaycast, raw, ba); }
            uint8_t off2 = 0; void* ea[1] = {&off2}; inv(g_bi.setEnabled, c, ea);   // буква прячется, иконка поверх
            g_bi.done.insert(id);
            logf_("иконки кнопок: «%s» заменена иконкой", t.c_str());
        }
    }
    unlink(guard.c_str());   // дошли до конца без падения
    g_bi.guardSet = false;
}
// [BTN-ICONS] конец

// [AUTO-TOUR] начало. Автовыгрузка текстур обходом сцен без участия игрока. Убирается целиком: этот блок, вызов tour_tick() в update(),
// поле exportedTotal в TpState и кнопка в лаунчере (TexturePacks.startTour/stopTour/tourStatus, btn_pack_tour в page_mods.xml).
// Лаунчер кладёт maps/_export_tour (строка 1 = следующая сцена по порядку сборки, строка 2 = сцена, которую грузили, -1 = никакая) и
// maps/_export_textures. Игра при запуске ждёт ~10 с, потом по очереди грузит каждую сцену сборки и стоит в ней ~14 с, пока tp_tick пишет PNG.
// Если игра упала на сцене, при следующем запуске она пропускается, остальные продолжаются. В конце флаги снимаются сами, игра возвращается
// в стартовую сцену. Статус для лаунчера: maps/_export_status.txt.
struct TourState {
    int phase = 0;                 // 0 ждём/выключено, 1 грузим следующую, 2 ждём смену сцены, 3 стоим в сцене
    bool inited = false;
    int count = 0, next = 0, cur = -1;
    long long bootAt = 0, t = 0, loadedAt = 0;
    std::string startScene, before, curName;
    void *getCount = nullptr, *getPath = nullptr;
    bool useNames = false;                 // API списка сцен у игры недоступен: идём по именам
    std::vector<std::string> names;
} g_tour;

void tour_status(const std::string& s) {
    if (FILE* f = fopen((g_mapsDir + "/_export_status.txt").c_str(), "w")) { fputs(s.c_str(), f); fclose(f); }
}

void tour_save() {
    if (FILE* f = fopen((g_mapsDir + "/_export_tour").c_str(), "w")) { fprintf(f, "%d\n%d\n", g_tour.next, g_tour.cur); fclose(f); }
}

void tour_finish(bool done, const std::string& why) {
    unlink((g_mapsDir + "/_export_tour").c_str());
    if (done) unlink((g_mapsDir + "/_export_textures").c_str());   // при неудаче выгрузка остаётся включённой: текстуры пишутся, пока ходишь сам
    char b[256];
    snprintf(b, sizeof b, "%s Выгружено файлов: %d.", why.c_str(), g_tp.exportedTotal);
    tour_status(done ? std::string("Готово. ") + b : std::string(b) + " Выгрузка остаётся включённой, ходи по сценам сам.");
    logf_("автовыгрузка текстур: %s", b);
    g_tour.phase = 0;
    g_tour.inited = false;
    if (done) { const std::string back = g_tour.useNames ? std::string("hub") : g_tour.startScene; if (!back.empty() && back != g_scene) load_scene(back); }
}

void tour_tick(long long now) {
    static long long chk = 0, waitLog = 0;
    if (g_tour.phase == 0 || g_tour.phase == 3) {
        if (now - chk < 500 && g_tour.phase == 0) return;
        chk = now;
    }
    if (access((g_mapsDir + "/_export_tour").c_str(), F_OK) != 0) {   // флага нет (или сняли кнопкой «Остановить»)
        if (g_tour.phase != 0) logf_("автовыгрузка текстур: остановлена");
        g_tour.phase = 0;
        g_tour.inited = false;
        g_tour.bootAt = 0;
        return;
    }
    if (!g_tour.inited) {
        if (g_scene.empty() || !F.load_scene) {   // g_engineOk не требуем: он про движок карт и может быть false, а обходу сцен он не нужен
            if (now - waitLog > 15000) { waitLog = now; logf_("автовыгрузка текстур: флаг есть, жду (сцена «%s», загрузка сцен %s)", g_scene.c_str(), F.load_scene ? "есть" : "НЕДОСТУПНА"); }
            return;
        }
        if (g_scene != "hub") {   // обход стартует из хаба: игрок уже выбрал сохранение, сцены грузятся поверх живой игры
            if (now - waitLog > 15000) { waitLog = now; logf_("автовыгрузка текстур: жду хаб (сейчас «%s»): выбери сохранение и зайди в игру", g_scene.c_str()); }
            g_tour.bootAt = 0;
            return;
        }
        if (!g_tour.bootAt) { g_tour.bootAt = now; logf_("автовыгрузка текстур: хаб, начну через 10 с"); return; }
        if (now - g_tour.bootAt < 10000) return;
        g_tour.inited = true;
        g_tour.startScene = g_scene;
        std::vector<unsigned char> raw;
        if (read_file(g_mapsDir + "/_export_tour", raw)) {
            std::string txt((const char*)raw.data(), raw.size());
            int n = 0, c = -1;
            if (sscanf(txt.c_str(), "%d %d", &n, &c) >= 1) { g_tour.next = n < 0 ? 0 : n; g_tour.cur = c; }
        }
        if (g_tour.cur >= 0) {   // игра упала внутри этой сцены: пропускаем её
            logf_("автовыгрузка текстур: игра упала на сцене %d, пропускаю", g_tour.cur);
            g_tour.next = g_tour.cur + 1;
            g_tour.cur = -1;
            unlink((g_mapsDir + "/_tp_guard").c_str());
            tour_save();
        }
        void* smk = bearite_find_class("UnityEngine.SceneManagement", "SceneManager");
        void* suk = bearite_find_class("UnityEngine.SceneManagement", "SceneUtility");
        g_tour.getCount = sc_method(smk, "get_sceneCountInBuildSettings", 0);
        g_tour.getPath = sc_method(suk, "GetScenePathByBuildIndex", 1);
        void* cv = g_tour.getCount ? inv(g_tour.getCount, nullptr) : nullptr;
        g_tour.count = cv ? *(const int*)obj_unbox(cv) : 0;
        logf_("автовыгрузка текстур: сцен в сборке %d, начинаю с %d (счёт=%d путь=%d)", g_tour.count, g_tour.next, g_tour.getCount != 0, g_tour.getPath != 0);
        g_tour.useNames = g_tour.count <= 0 || !g_tour.getPath;
        if (g_tour.useNames) {   // у игры нет API списка сцен (вырезан): идём по именам, известным из логов; чужих имён Unity просто не найдёт
            g_tour.names = {"hub", "hive", "backrooms", "level_1", "level_2", "level_3", "level_4", "level_5", "level_6", "level_7", "level_8", "level_9", "level_10",
                            "level_11", "level_12", "level_13", "level_14", "level_15", "level_16", "level_17", "level_18", "level_19", "level_20", "save_select", "credits"};
            g_tour.count = (int)g_tour.names.size();
            logf_("автовыгрузка текстур: списка сцен у игры нет, иду по именам (%d), несуществующие пропущу", g_tour.count);
        }
        g_tour.phase = 1;
        g_tour.t = 0;
    }
    if (now < g_tour.t) return;
    if (g_tour.phase == 1) {
        if (g_tour.next >= g_tour.count) { tour_finish(true, "Все сцены пройдены."); return; }
        g_tour.cur = g_tour.next;
        tour_save();
        int idx = g_tour.cur;
        void* a[1] = {&idx};
        std::string path = g_tour.useNames ? g_tour.names[idx] : utf8(inv(g_tour.getPath, nullptr, a));
        size_t sl = path.find_last_of('/');
        g_tour.curName = path.substr(sl == std::string::npos ? 0 : sl + 1);
        char b[256];
        snprintf(b, sizeof b, "Идёт выгрузка: сцена %d из %d (%s). Выгружено файлов: %d. Ничего не трогай в игре.", idx + 1, g_tour.count, g_tour.curName.c_str(), g_tp.exportedTotal);
        tour_status(b);
        if (g_tour.useNames && g_scene == path) {   // уже в этой сцене: просто стоим и выгружаем
            g_tp.scene = g_scene; g_tp.burst = 0; g_tp.nextScan = now + 500;
            g_tour.phase = 3; g_tour.t = now + 14000;
            return;
        }
        if (path.empty() || !load_scene(path)) {
            logf_("автовыгрузка текстур: сцена %d не загрузилась, пропускаю", idx);
            g_tour.next = idx + 1; g_tour.cur = -1; tour_save();
            g_tour.t = now + 1000;
            return;
        }
        g_tour.before = g_scene;
        g_tour.loadedAt = now;
        g_tour.phase = 2;
        g_tour.t = now + 500;
    } else if (g_tour.phase == 2) {
        bool changed = g_scene != g_tour.before;
        if (!changed && g_tour.useNames && now - g_tour.loadedAt > 7000) {
            logf_("автовыгрузка текстур: сцены «%s» нет в игре, пропускаю", g_tour.curName.c_str());
            g_tour.next = g_tour.cur + 1; g_tour.cur = -1; tour_save();
            g_tour.phase = 1; g_tour.t = now + 300;
            return;
        }
        if (changed || now - g_tour.loadedAt > 7000) {   // сцена сменилась (или та же самая перезагрузилась)
            g_tp.scene = g_scene; g_tp.burst = 0; g_tp.nextScan = now + 1500;
            g_tour.phase = 3;
            g_tour.t = now + 14000;
        } else g_tour.t = now + 500;
    } else if (g_tour.phase == 3) {
        g_tour.next = g_tour.cur + 1;
        g_tour.cur = -1;
        tour_save();
        g_tour.phase = 1;
        g_tour.t = now + 300;
    }
}
// [AUTO-TOUR] конец

void update() {
    long long now = now_ms();
    reload_maps();
    cmd_poll();
    publish_positions(now);
    try { replay_tick(now); } catch (...) {}
    try { pm_tick(now, false); } catch (...) {}
    try { w_tick(now); } catch (...) {}
    try { ws_tick(now); } catch (...) {}
    bool slow = now - g_lastSlow >= 500;
    if (slow) {
        g_lastSlow = now;
        publish_room();
        publish_players();
        std::string sc = read_scene();
        if (!sc.empty() && sc != g_scene) {
            logf_("сцена: «%s» → «%s»", g_scene.c_str(), sc.c_str());
            g_scene = sc;
            world_exit(false);  // объекты прошлой сцены уже уничтожены
            drop_all_live();    // Unity сам уничтожил объекты прошлой сцены
            drop_textures();
            rp_reset();
            drop_player();
            g_worldRt.clear();
            pick_world_file();
            if (!g_pendingWorld.empty()) {
                if (g_scene == HOST_SCENE) g_worldRt = g_pendingWorld;
                g_pendingWorld.clear();
            }
            refresh_world_want();
            g_dirty = true;
        } else if (!check_alive()) {
            logf_("объекты карт пропали без смены сцены, строю заново");
            world_exit(true);  // сцена та же: возвращаем спрятанное
            drop_all_live();
            drop_textures();
            g_dirty = true;
        }
    }
    try { tp_tick(now); } catch (...) {}
    try { btn_icons_tick(now); } catch (...) {}   // [BTN-ICONS]
    try { level_ready_tick(now); } catch (...) {}   // [LOAD-HOLD]
    try { tour_tick(now); } catch (...) {}   // [AUTO-TOUR]
    if (slow) { try { nick_tick(); } catch (...) {} }
    if (g_dirty && g_engineOk) {
        g_dirty = false;
        if (g_status != "ok") { g_status = "ok"; g_msg.clear(); }
        // защита от цикла падений: файл остаётся, если игра упала внутри sync_all
        std::string guard = g_mapsDir + "/_guard";
        if (FILE* gf = fopen(guard.c_str(), "w")) { fputs("sync", gf); fclose(gf); }
        sync_all();
        g_in_sync = false;
        unlink(guard.c_str());
    }
    prompt_poll(now);
    if (g_engineOk && !g_dirty) portals_tick(now);
    if (slow && g_engineOk) {
        std::string guard = g_mapsDir + "/_guard";
        if (FILE* gf = fopen(guard.c_str(), "w")) { fputs("мир", gf); fclose(gf); }
        g_in_sync = true;
        world_update(now);
        g_in_sync = false;
        unlink(guard.c_str());
    }
    if (slow) {
        std::string cam = read_camera();
        write_state(cam);
    }
}

std::atomic<pid_t> g_main{0};
std::mutex g_latchMu;
pid_t g_ids[8];
int g_cnt[8];
int g_nids = 0, g_total = 0;

void latch(pid_t me) {
    std::lock_guard<std::mutex> lk(g_latchMu);
    if (g_main.load() != 0) return;
    int i = 0;
    for (; i < g_nids; ++i) if (g_ids[i] == me) break;
    if (i == g_nids) { if (g_nids >= 8) return; g_ids[g_nids++] = me; g_cnt[i] = 0; }
    ++g_cnt[i];
    if (++g_total >= 300) {
        int best = 0;
        for (int k = 1; k < g_nids; ++k) if (g_cnt[k] > g_cnt[best]) best = k;
        g_main.store(g_ids[best]);
        logf_("главный поток Unity: tid=%d (%d из %d вызовов)", (int)g_ids[best], g_cnt[best], g_total);
    }
}

thread_local bool t_busy = false;

void on_tick() {
    pid_t me = gettid();
    pid_t m = g_main.load(std::memory_order_relaxed);
    if (m == 0) { latch(me); return; }
    if (m != me || t_busy) return;
    long long now = now_ms();
    if (g_engineOk && !g_dirty) {  // анимации двигаем каждый кадр, а не раз в 100 мс вместе с остальным тиком
        t_busy = true;
        try { anim_tick(now); } catch (...) {}
        try { ed_cam_tick(); } catch (...) {}
        t_busy = false;
    }
    // нажатия на наши кнопки ловим каждый кадр: быстрый тап короче 100 мс иначе пропадал, и кнопку приходилось жать дважды
    // get_deltaTime/get_time зовут сотни раз за кадр, поэтому опрос не чаще раза в ~12 мс
    static long long s_lastPoll = 0;
    if (now - s_lastPoll >= 12) {
        s_lastPoll = now;
        t_busy = true;
        try { ws_poll(); } catch (...) {}
#if defined(__arm__)
        try { pm_poll(); } catch (...) {}
#endif
        t_busy = false;
    }
    if (now - g_lastTick < 100) return;
    g_lastTick = now;
    t_busy = true;
    update();
    t_busy = false;
}

float (*o_dt)(const void*);
float (*o_udt)(const void*);
float (*o_time)(const void*);
float (*o_utime)(const void*);
float h_dt(const void* mi) { float r = o_dt(mi); on_tick(); return r; }
float h_udt(const void* mi) { float r = o_udt(mi); on_tick(); return r; }
float h_time(const void* mi) { float r = o_time(mi); on_tick(); return r; }
float h_utime(const void* mi) { float r = o_utime(mi); on_tick(); return r; }


bool bind_il2cpp() {
    gch_new = sym<uintptr_t (*)(void*, int)>("il2cpp_gchandle_new");
    gch_target = sym<void* (*)(uintptr_t)>("il2cpp_gchandle_get_target");
    gch_free = sym<void (*)(uintptr_t)>("il2cpp_gchandle_free");
    obj_unbox = sym<void* (*)(void*)>("il2cpp_object_unbox");
    obj_class = sym<void* (*)(void*)>("il2cpp_object_get_class");
    class_name = sym<const char* (*)(void*)>("il2cpp_class_get_name");
    str_chars = sym<const uint16_t* (*)(void*)>("il2cpp_string_chars");
    str_len = sym<int (*)(void*)>("il2cpp_string_length");
    class_type = sym<void* (*)(void*)>("il2cpp_class_get_type");
    type_object = sym<void* (*)(void*)>("il2cpp_type_get_object");
    class_methods = sym<void* (*)(void*, void**)>("il2cpp_class_get_methods");
    method_name = sym<const char* (*)(void*)>("il2cpp_method_get_name");
    method_pcount = sym<uint32_t (*)(void*)>("il2cpp_method_get_param_count");
    method_param = sym<void* (*)(void*, uint32_t)>("il2cpp_method_get_param");
    class_from_type = sym<void* (*)(void*)>("il2cpp_class_from_type");
    obj_new = sym<void* (*)(void*)>("il2cpp_object_new");
    arr_new = sym<void* (*)(void*, uintptr_t)>("il2cpp_array_new");
    get_corlib = sym<void* (*)()>("il2cpp_get_corlib");
    return gch_new && gch_target && gch_free && obj_unbox && obj_class && class_name && str_chars && str_len &&
           class_type && type_object && class_methods && method_name && method_pcount && method_param && class_from_type;
}

void* type_of(const char* ns, const char* name) {
    void* k = bearite_find_class(ns, name);
    if (!k) return nullptr;
    void* o = type_object(class_type(k));
    if (o) gch_new(o, 0);  // держим объект Type живым навсегда
    return o;
}

void bind_unity() {
    void* go = bearite_find_class("UnityEngine", "GameObject");
    void* tr = bearite_find_class("UnityEngine", "Transform");
    void* cm = bearite_find_class("UnityEngine", "Component");
    void* ob = bearite_find_class("UnityEngine", "Object");
    void* rd = bearite_find_class("UnityEngine", "Renderer");
    void* mt = bearite_find_class("UnityEngine", "Material");
    void* co = bearite_find_class("UnityEngine", "Collider");
    void* ca = bearite_find_class("UnityEngine", "Camera");
    void* sm = bearite_find_class("UnityEngine.SceneManagement", "SceneManager");
    void* sc = bearite_find_class("UnityEngine.SceneManagement", "Scene");
    auto m0 = [](void* k, const char* n, int argc) { return k ? bearite_il2.class_get_method_from_name(k, n, argc) : nullptr; };
    F.create_primitive = m0(go, "CreatePrimitive", 1);
    F.get_transform = m0(cm, "get_transform", 0);  // для компонентов (камера)
    F.go_transform = m0(go, "get_transform", 0);   // для GameObject
    F.set_position = m0(tr, "set_position", 1);
    F.set_scale = m0(tr, "set_localScale", 1);
    F.set_euler = m0(tr, "set_eulerAngles", 1);
    F.get_position = m0(tr, "get_position", 0);
    F.get_forward = m0(tr, "get_forward", 0);
    F.cam_main = m0(ca, "get_main", 0);
    F.set_name = m0(ob, "set_name", 1);
    F.destroy = m0(ob, "Destroy", 1);
    F.get_active = m0(go, "get_activeSelf", 0);
    F.set_layer = m0(go, "set_layer", 1);
    F.get_layer = m0(go, "get_layer", 0);
    if (void* smk = bearite_find_class("UnityEngine.SceneManagement", "SceneManager")) {
        // методы загрузки сцены в сборке могли вырезать: пробуем все известные варианты
        const char* names[] = {"LoadScene", "LoadSceneAsync"};
        for (const char* n : names) {
            if (!F.load_scene) { F.load_scene = find_method_types(smk, n, {"String"}); if (F.load_scene) { F.load_arity = 1; logf_("загрузка сцен: %s(String)", n); } }
        }
        for (const char* n : names) {
            if (!F.load_scene) { F.load_scene = find_method_types(smk, n, {"String", "LoadSceneMode"}); if (F.load_scene) { F.load_arity = 2; logf_("загрузка сцен: %s(String, LoadSceneMode)", n); } }
        }
        if (!F.load_scene) dump_class("UnityEngine.SceneManagement", "SceneManager");
    }
    logf_("загрузка сцен: метод=%d, get_layer=%d", F.load_scene != nullptr, F.get_layer != nullptr);
    F.go_ctor_str = find_method_types(go, ".ctor", {"String"});
    F.set_active = m0(go, "SetActive", 1);
    if (void* trk = bearite_find_class("UnityEngine", "Transform")) F.set_parent = find_method_types(trk, "SetParent", {"Transform"});
    F.instantiate_parent = find_method_types(ob, "Instantiate", {"Object", "Transform"});
    F.destroy_imm = m0(ob, "DestroyImmediate", 1);
    try { resolve_symoffs(); } catch (...) {}
    if (access((g_mapsDir + "/_dumpclasses").c_str(), F_OK) == 0) scan_classes();   // полная разведка — только по флаг-файлу (иначе лог тонет в тысячах строк)
    else { try { scan_classes(true); } catch (...) {} }   // [HIVE-SCAN] временно: найти, чем игра блокирует улей в мультиплеере
    F.get_component = find_method_p0(go, "GetComponent", 1, "Type");
    F.get_material = m0(rd, "get_material", 0);
    F.set_color = m0(mt, "set_color", 1);
    F.collider_enabled = m0(co, "set_enabled", 1);
    F.col_is_trigger = m0(co, "get_isTrigger", 0);
    F.instantiate = find_method_types(ob, "Instantiate", {"Object"});
    F.get_local_scale = m0(tr, "get_localScale", 0);
    F.get_lossy_scale = m0(tr, "get_lossyScale", 0);
    F.type_mono = type_of("UnityEngine", "MonoBehaviour");
    if (void* bh = bearite_find_class("UnityEngine", "Behaviour")) {
        F.beh_get_enabled = m0(bh, "get_enabled", 0);
        F.beh_set_enabled = m0(bh, "set_enabled", 1);
    }
    F.get_comps_children = find_method_types(go, "GetComponentsInChildren", {"Type", "Boolean"});
    F.get_scene = m0(sm, "GetActiveScene", 0);
    F.scene_name = m0(sc, "GetNameInternal", 1);
    F.tex2d = bearite_find_class("UnityEngine", "Texture2D");
    F.set_main_tex = find_method_p0(mt, "set_mainTexture", 1, "Texture");
    F.set_main_tex_scale = find_method_p0(mt, "set_mainTextureScale", 1, "Vector2");
    F.set_hideflags = m0(ob, "set_hideFlags", 1);
    F.image_conv = bearite_find_class("UnityEngine", "ImageConversion");
    F.get_iid = m0(ob, "GetInstanceID", 0);
    F.get_parent = m0(tr, "get_parent", 0);
    F.get_child_count = m0(tr, "get_childCount", 0);
    F.get_gameobject = m0(cm, "get_gameObject", 0);
    F.get_root = m0(tr, "get_root", 0);
    F.find_tag = find_method_p0(go, "FindWithTag", 1, "String");
    F.find_obj = find_method_p0(ob, "FindObjectOfType", 1, "Type");
    F.find_objs = find_method_p0(ob, "FindObjectsOfType", 1, "Type");
    F.find_objs_sorted = find_method_types(ob, "FindObjectsByType", {"Type", "FindObjectsSortMode"});
    if (void* rsk = bearite_find_class("UnityEngine", "Resources")) F.find_all = find_method_p0(rsk, "FindObjectsOfTypeAll", 1, "Type");
    logf_("поиск среди всех загруженных объектов: %d", F.find_all != nullptr);
    F.rend_set_enabled = m0(rd, "set_enabled", 1);
    F.rend_get_enabled = m0(rd, "get_enabled", 0);
    F.col_get_enabled = m0(co, "get_enabled", 0);
    F.cam_set_flags = m0(ca, "set_clearFlags", 1);
    F.cam_get_flags = m0(ca, "get_clearFlags", 0);
    F.cam_set_bg = m0(ca, "set_backgroundColor", 1);
    F.cam_get_bg = m0(ca, "get_backgroundColor", 0);
    F.type_cc = type_of("UnityEngine", "CharacterController");
    g_typeTransform = type_of("UnityEngine", "Transform");
    F.type_kcm = type_of("KinematicCharacterController", "KinematicCharacterMotor");
    if (void* kk = bearite_find_class("KinematicCharacterController", "KinematicCharacterMotor"))
        F.kcm_set_pos = find_method_types(kk, "SetPosition", {"Vector3", "Boolean"});
    logf_("KinematicCharacterMotor: тип=%d SetPosition=%d", F.type_kcm != nullptr, F.kcm_set_pos != nullptr);
    void* shd = bearite_find_class("UnityEngine", "Shader");
    F.mat_has_prop = find_method_types(mt, "HasProperty", {"String"});
    F.mat_set_tex = find_method_types(mt, "SetTexture", {"String", "Texture"});
    F.mat_set_scale = find_method_types(mt, "SetTextureScale", {"String", "Vector2"});
    F.mat_get_shader = m0(mt, "get_shader", 0);
    F.get_name = m0(ob, "get_name", 0);
    F.mat_get_main_tex = m0(mt, "get_mainTexture", 0);
    F.shader_find = find_method_p0(shd, "Find", 1, "String");
    F.rend_set_material = m0(rd, "set_material", 1);
    F.mat_class = mt;
    F.mat_ctor_shader = find_method_types(mt, ".ctor", {"Shader"});
    F.rend_bounds = m0(rd, "get_bounds", 0);
    F.type_renderer = type_of("UnityEngine", "Renderer");
    F.type_collider = type_of("UnityEngine", "Collider");
}

void (*o_pause_menu)(void*, uint8_t, const void*) = nullptr;
/** Меню паузы игры открыто/закрыто (в мультиплеере время при этом не останавливается): пишем maps/_menu для кнопки «Моды». */
void h_pause_menu(void* self, uint8_t en, const void* mi) {
    static int lastV = -1;
    int v = en ? 1 : 0;
    if (o_pause_menu) o_pause_menu(self, en, mi);   // сперва игра включает панель, потом дорабатываем её в том же кадре
    g_pmOpen = v != 0;
    if (v) { g_pmOpenAt = now_ms(); g_pmTries = 0; g_pmMiss = 0; g_pmSetup = true; pm_status("wait"); }
    if (v != lastV) {
        lastV = v;
        std::string path = g_mapsDir + "/_menu", tmp = g_mapsDir + "/.menu.tmp";
        if (FILE* f = fopen(tmp.c_str(), "w")) { fputs(v ? "1" : "0", f); fclose(f); rename(tmp.c_str(), path.c_str()); }
        logf_("меню паузы игры: %s", v ? "открыто" : "закрыто");
    }
    if (v) { try { pm_tick(now_ms(), true); pm_tick(now_ms(), true); } catch (...) {} }
}

void (*o_load_level)(void*, const void*) = nullptr;
/** Родная платформа запускает уровень. Если это наша копия — запоминаем мир: игра сама загрузит level_1 (с родным окном и переходом),
 *  а движок откроет в нём мир, как только сцена сменится. */
void h_load_level(void* self, const void* mi) {
    try {
        { long long t = now_ms(); g_tp.loadStart = t; g_tp.loadUntil = t + 12000; g_tp.nextScan = t; g_tp.burst = 0; g_tp.levelLoad = true; }   // начало загрузки уровня: текстуры подменяем, пока идёт экран загрузки
        void* go = self && F.get_gameobject ? inv(F.get_gameobject, self) : nullptr;
        void* tr = go && F.go_transform ? inv(F.go_transform, go) : nullptr;
        void* root = tr && F.get_root ? inv(F.get_root, tr) : nullptr;
        auto it = root ? g_cloneWorld.find(inst_id(root)) : g_cloneWorld.end();
        if (it != g_cloneWorld.end()) {
            if (const MapSpec* t = find_spec(it->second)) {
                g_noReturnLoad = false;
                g_pendingWorld = t->id;
                g_returnScene = g_scene;
                g_pending = V3{t->off[0] + t->scale * t->spawn[0], t->off[1] + t->scale * t->spawn[1], t->off[2] + t->scale * t->spawn[2]};
                g_hasPending = true;
                logf_("платформа запускает уровень: после загрузки открою мир «%s» (вернусь в «%s»)", t->name.c_str(), g_scene.c_str());
            }
        }
    } catch (...) {}
    if (o_load_level) o_load_level(self, mi);
}

int hook_time(const char* name, void* repl, void** orig) {
#if defined(__arm__)
    // arm32: управляемая обёртка icall начинается с «ldr r0,[pc,#N]; ldr r0,[pc,r0]» — Dobby такое не переносит (аварийный SIGILL).
    // Вместо обёртки перехватываем сам icall из libunity: он вызывается теми же вызовами и ничего лишнего не принимает.
    if (auto resolve = sym<void* (*)(const char*)>("il2cpp_resolve_icall")) {
        std::string full = std::string("UnityEngine.Time::") + name;
        if (void* fn = resolve(full.c_str())) {
            int rc = A->hook(fn, repl, orig);
            logf_("перехват icall %s: %s", full.c_str(), rc == 0 ? "готово" : "не удался");
            return rc;
        }
    }
#endif
    return bearite_hook_method(A, ID, "UnityEngine", "Time", name, 0, repl, orig);
}

}  // namespace

// ---- настройки встроенного мода (вкладка «Установлено»): размер медведя, монеты, ворота, косметика ----
static void (*o_bs_update)(void* self, const void* mi) = nullptr;
static uint8_t (*o_bs_gate)(void* self, void* level, const void* mi) = nullptr;
static uint8_t (*o_bs_cos)(void* self, void* cosmetic, const void* mi) = nullptr;
static uint8_t (*o_bs_cos_max)(void* self, void* cosmetic, const void* mi) = nullptr;
static void (*o_bs_add_coins)(void* self, int amount, const void* mi) = nullptr;
static bool g_bsSized = false;

/** Размер медведя: масштаб корневого объекта игрока. 1 — обычный, при возврате к 1 масштаб сбрасывается. */
static void bs_apply_size(void* self) {
    double s = A ? A->get_float(ID, "size", 1.0) : 1.0;
    if (s < 0.05) s = 1.0;
    bool want = std::fabs(s - 1.0) > 1e-3;
    if (!want && !g_bsSized) return;
    if (!self || !F.get_transform || !F.set_scale) return;
    void* tr = inv(F.get_transform, self);
    if (!tr) return;
    float v[3] = {(float)s, (float)s, (float)s};
    void* a[1] = {v};
    inv(F.set_scale, tr, a);
    g_bsSized = want;
}
static void h_bs_update(void* self, const void* mi) {
    o_bs_update(self, mi);
    bs_apply_size(self);
}
static uint8_t h_bs_gate(void* self, void* level, const void* mi) {
    if (A && A->get_bool(ID, "open_gates", 0)) return 1;
    return o_bs_gate(self, level, mi);
}
static uint8_t h_bs_cos(void* self, void* cosmetic, const void* mi) {
    if (A && A->get_bool(ID, "cosmetics", 0)) return 1;
    return o_bs_cos(self, cosmetic, mi);
}
static uint8_t h_bs_cos_max(void* self, void* cosmetic, const void* mi) {
    if (A && A->get_bool(ID, "cosmetics", 0)) return 1;
    return o_bs_cos_max(self, cosmetic, mi);
}
static void h_bs_add_coins(void* self, int amount, const void* mi) {
    long long m = A ? A->get_int(ID, "coin_mult", 1) : 1;
    if (m < 1) m = 1;
    if (m > 10) m = 10;
    if (amount > 0 && m > 1) amount = (int)(amount * m);
    o_bs_add_coins(self, amount, mi);
}

extern "C" __attribute__((visibility("default"))) void bearite_mod_init(const BeariteApi* api, const char* mod_id) {
    A = api;
    ID = mod_id;
    if (api->version != BEARITE_API_VERSION || !api->data_dir) {
        api->log(mod_id, "несовместимая версия API лаунчера");
        return;
    }
    logf_("сборка мода: %s %s", __DATE__, __TIME__);
    char msg[200];
    snprintf(msg, sizeof msg, "встроенный мод Bearite запущен (сборка %s %s, круги v2), libil2cpp: база=%p", __DATE__, __TIME__, api->module_base("libil2cpp.so"));
    api->log(mod_id, msg);

    g_mapsDir = std::string(api->data_dir()) + "/maps";
    g_guardPath = g_mapsDir + "/_guard";
    mkdir(g_mapsDir.c_str(), 0775);

    if (!bearite_il2cpp_init(api) || !bind_il2cpp()) {
        g_status = "error";
        g_msg = "не найдены функции IL2CPP";
        write_state("");
        return;
    }
    bind_unity();
    tp_init();

    std::string missing;
    if (!F.create_primitive) missing += " GameObject.CreatePrimitive";
    if (!F.go_transform) missing += " GameObject.get_transform";
    if (!F.set_position) missing += " Transform.set_position";
    if (!F.set_scale) missing += " Transform.set_localScale";
    if (!F.set_euler) missing += " Transform.set_eulerAngles";
    if (!F.destroy) missing += " Object.Destroy";
    g_engineOk = missing.empty();
    std::string guard = g_mapsDir + "/_guard";
    if (g_engineOk && access(guard.c_str(), F_OK) == 0) {
        g_engineOk = false;
        g_status = "error";
        g_msg = "в прошлый раз игра упала при построении карты, карты отключены (во вкладке «Карты» есть кнопка сброса)";
        logf_("%s", g_msg.c_str());
    } else if (!g_engineOk) {
        g_status = "error";
        g_msg = "в игре вырезаны методы Unity:" + missing;
        logf_("движок карт не запущен, нет методов:%s", missing.c_str());
        dump_class("UnityEngine", "GameObject");
        dump_class("UnityEngine", "Transform");
    } else {
        g_status = "ok";
        if (!F.get_component || !F.get_material || !F.set_color || !F.type_renderer)
            logf_("цвет объектов недоступен (нет Renderer/Material в игре)");
        if (!F.get_scene || !F.scene_name) logf_("имя сцены недоступно, привязка карт к сцене не работает");
        if (!F.cam_main || !F.get_position || !F.get_forward) logf_("позиция камеры недоступна, «перед камерой» не работает");
        logf_("текстуры: Texture2D=%d mainTexture=%d объект_new=%d; мир: поиск=%d%d%d тег=%d CharacterController=%d небо=%d",
              F.tex2d != nullptr, F.set_main_tex != nullptr, obj_new != nullptr, F.find_objs != nullptr, F.find_objs_sorted != nullptr,
              F.find_obj != nullptr, F.find_tag != nullptr, F.type_cc != nullptr, F.cam_set_bg != nullptr);
    }

    int hooks = 0;
    if (hook_time("get_deltaTime", (void*)h_dt, (void**)&o_dt) == 0) ++hooks;
    if (hook_time("get_unscaledDeltaTime", (void*)h_udt, (void**)&o_udt) == 0) ++hooks;
    if (hook_time("get_time", (void*)h_time, (void**)&o_time) == 0) ++hooks;
    if (hook_time("get_unscaledTime", (void*)h_utime, (void**)&o_utime) == 0) ++hooks;
    {
        int rc = bearite_hook_method(A, ID, "", "LevelEntrance", "LoadLevel", 0, (void*)h_load_level, (void**)&o_load_level);
        if (rc != 0) logf_("перехват запуска уровня платформой: не вышло (%d)", rc);
    }
    {   // [LOAD-HOLD] конец загрузки уровня: откладываем, пока подменяются текстуры
        std::string gp = g_mapsDir + "/_ready_guard";
        if (access(gp.c_str(), F_OK) == 0) logf_("перехват конца загрузки уровня: прошлый раз игра упала на нём, не ставлю (удали maps/_ready_guard, чтобы вернуть)");
        else {
            int rc = bearite_hook_method(A, ID, "", "LevelLoader", "OnLevelLoadedAndAdDisplayed", 0, (void*)h_lvl_ready, (void**)&o_lvl_ready);
            logf_("перехват конца загрузки уровня: %s", rc == 0 ? "готово" : "не вышло");
        }
    }
    // StudioUI.OnEnable не перехватываем: у него первая команда — ветвление, ARM-перехватчик такое не переносит, а Dobby роняет игру
    {
        int rc = bearite_hook_method(A, ID, "", "PauseMenuManager", "EnablePauseMenu", 1, (void*)h_pause_menu, (void**)&o_pause_menu);
        if (rc != 0) logf_("перехват меню паузы: не вышло (%d)", rc);
    }
    {
#if defined(__arm__)
        // arm32: диагностика аварии на экране выбора сохранения (Button.Press, null this) — пока без перехвата нажатий кнопок
        logf_("arm32: перехват нажатий кнопок UI пропущен (диагностика)");
#else
        int r1 = bearite_hook_method(A, ID, "UnityEngine.UI", "Button", "OnPointerClick", 1, (void*)h_btn_click, (void**)&o_btn_click);
        int r2 = bearite_hook_method(A, ID, "UnityEngine.UI", "Button", "OnSubmit", 1, (void*)h_btn_submit, (void**)&o_btn_submit);
        if (r1 != 0 || r2 != 0) logf_("перехват нажатий кнопок UI: OnPointerClick=%d OnSubmit=%d", r1, r2);
#endif
    }
    {
        int r1 = bearite_hook_method(A, ID, "Photon.Pun", "PhotonNetwork", "CreateRoom", 4, (void*)h_create_room, (void**)&o_create_room);
        int r2 = bearite_hook_method(A, ID, "Photon.Pun", "PhotonNetwork", "JoinOrCreateRoom", 4, (void*)h_join_create_room, (void**)&o_join_create_room);
        if (r1 != 0 && r2 != 0) logf_("перехват создания комнаты: не вышло (%d, %d)", r1, r2);
    }
    {
        int rc = bearite_hook_method(A, ID, "Photon.Pun", "PhotonNetwork", "ConnectUsingSettings", 0, (void*)h_connect_settings, (void**)&o_connect_settings);
        logf_("Photon: перехват ConnectUsingSettings: %s", rc == 0 ? "готово" : "не вышло");
    }
    scan_loading_screen();   // [LOAD-HOLD] какие классы отвечают за экран загрузки
    dump_class("Photon.Pun", "PhotonServerSettings");
    dump_class("Photon.Realtime", "AppSettings");
    dump_class("Photon.Realtime", "RoomOptions");
    dump_class("Photon.Realtime", "Room");
    dump_class("UnityEngine.AddressableAssets", "Addressables");   // [AUTO-TOUR] смотрим, чем можно догрузить текстуры, которых нет в сценах
    dump_class("UnityEngine.AddressableAssets", "AssetReference");
    // гардероб: разбираем классы косметики, чтобы потом добавить свою вкладку и свои аксессуары
    for (const char* cn : {"CosmeticGridController", "OutfitGridController", "CosmeticDisplayer", "CosmeticShopGenerator",
                           "AddressablePrefab", "CosmeticWithLevelV2", "CosmeticLevelMeshChanger", "SkinLevelPreview", "BearSkinLevelApplier",
                           "BearTransformReferences", "BearCosmetics", "CosmeticDataV2", "CosmeticComponent", "StudioUI"})
        dump_class("", cn);
    {
        int r1 = bearite_hook_method(A, ID, "", "PlayerBearController", "Update", 0, (void*)h_bs_update, (void**)&o_bs_update);
        int r2 = bearite_hook_method(A, ID, "", "SaveGame", "IsBearGateOpened", 1, (void*)h_bs_gate, (void**)&o_bs_gate);
        int r3 = bearite_hook_method(A, ID, "", "SaveGame", "IsCosmeticUnlocked", 1, (void*)h_bs_cos, (void**)&o_bs_cos);
        int r4 = bearite_hook_method(A, ID, "", "SaveGame", "IsCosmeticMaxLevelUnlocked", 1, (void*)h_bs_cos_max, (void**)&o_bs_cos_max);
        int r5 = bearite_hook_method(A, ID, "", "SaveGame", "AddTotalCoinCount", 1, (void*)h_bs_add_coins, (void**)&o_bs_add_coins);
        logf_("настройки мода: размер=%d ворота=%d косметика=%d монеты=%d", r1 == 0, r2 == 0, r3 == 0 && r4 == 0, r5 == 0);
    }
    hook_max_setter("RoomOptions");
    logf_("движок карт: хуков кадра %d, карты читаются из %s", hooks, g_mapsDir.c_str());
    if (hooks == 0) {
        g_status = "error";
        g_msg = "не удалось повесить хуки кадра";
    }
    write_state("");
}
