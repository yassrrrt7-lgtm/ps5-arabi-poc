/*
 * ArabiVision Offline — SceShellUI PUI Arabic Subtitle Renderer
 * Runs inside SceShellUI (Mono PUI) and renders Bottom-Center UTF-8 subtitles
 * received via loopback UDP :9029.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define VISION_UDP_PORT 9029

typedef struct MonoDomain MonoDomain;
typedef struct MonoThread MonoThread;
typedef struct MonoAssembly MonoAssembly;
typedef struct MonoImage MonoImage;
typedef struct MonoClass MonoClass;
typedef struct MonoMethod MonoMethod;
typedef struct MonoProperty MonoProperty;
typedef struct MonoObject MonoObject;
typedef struct MonoString MonoString;

/* Resolved by injector against SceShellUI's loaded Mono & system libraries */
extern MonoDomain *mono_get_root_domain(void);
extern MonoThread *mono_thread_attach(MonoDomain *);
extern MonoAssembly *mono_domain_assembly_open(MonoDomain *, const char *);
extern MonoImage *mono_assembly_get_image(MonoAssembly *);
extern MonoClass *mono_class_from_name(MonoImage *, const char *, const char *);
extern MonoMethod *mono_class_get_method_from_name(MonoClass *, const char *, int);
extern MonoProperty *mono_class_get_property_from_name(MonoClass *, const char *);
extern MonoMethod *mono_property_get_get_method(MonoProperty *);
extern MonoMethod *mono_property_get_set_method(MonoProperty *);
extern MonoObject *mono_runtime_invoke(MonoMethod *, void *, void **, MonoObject **);
extern MonoString *mono_string_new(MonoDomain *, const char *);
extern MonoObject *mono_object_new(MonoDomain *, MonoClass *);
extern void mono_runtime_object_init(MonoObject *);
extern void *mono_object_unbox(MonoObject *);
extern uint32_t mono_gchandle_new(MonoObject *, int);
extern void mono_gchandle_free(uint32_t);

static MonoDomain *g_dom = NULL;
static MonoImage *g_pui = NULL;
static MonoImage *g_app = NULL;

static int set_prop_obj(MonoClass *klass, MonoObject *obj, const char *prop, void *val) {
    if (!klass || !obj) return 0;
    MonoProperty *p = mono_class_get_property_from_name(klass, prop);
    MonoMethod *m = p ? mono_property_get_set_method(p) : NULL;
    if (!m) return 0;
    void *args[1] = { val };
    MonoObject *exc = NULL;
    mono_runtime_invoke(m, obj, args, &exc);
    return exc == NULL;
}

static int set_prop_val(MonoClass *klass, MonoObject *obj, const char *prop, void *val_ptr) {
    return set_prop_obj(klass, obj, prop, val_ptr);
}

static MonoObject *get_prop_obj(MonoClass *klass, MonoObject *obj, const char *prop) {
    if (!klass || !obj) return NULL;
    MonoProperty *p = mono_class_get_property_from_name(klass, prop);
    MonoMethod *m = p ? mono_property_get_get_method(p) : NULL;
    if (!m) return NULL;
    MonoObject *exc = NULL;
    MonoObject *res = mono_runtime_invoke(m, obj, NULL, &exc);
    return exc ? NULL : res;
}

static MonoObject *create_uicolor(float r, float g, float b, float a) {
    MonoClass *klass = mono_class_from_name(g_pui, "Sce.PlayStation.PUI", "UIColor");
    if (!klass) return NULL;
    MonoObject *obj = mono_object_new(g_dom, klass);
    if (!obj) return NULL;
    MonoMethod *ctor = mono_class_get_method_from_name(klass, ".ctor", 4);
    if (!ctor) return NULL;
    void *args[4] = { &r, &g, &b, &a };
    MonoObject *exc = NULL;
    mono_runtime_invoke(ctor, mono_object_unbox(obj), args, &exc);
    return exc ? NULL : obj;
}

static MonoObject *create_uifont(int size) {
    MonoClass *klass = mono_class_from_name(g_pui, "Sce.PlayStation.PUI", "UIFont");
    if (!klass) return NULL;
    MonoObject *obj = mono_object_new(g_dom, klass);
    if (!obj) return NULL;
    MonoMethod *ctor = mono_class_get_method_from_name(klass, ".ctor", 3);
    if (!ctor) return NULL;
    int style = 0, weight = 0;
    void *args[3] = { &size, &style, &weight };
    MonoObject *exc = NULL;
    mono_runtime_invoke(ctor, mono_object_unbox(obj), args, &exc);
    return exc ? NULL : obj;
}

static MonoObject *find_scene_root(void) {
    MonoClass *lm = mono_class_from_name(g_app, "Sce.Vsh.ShellUI.AppSystem", "LayerManager");
    if (!lm) return NULL;
    MonoMethod *find_fn = mono_class_get_method_from_name(lm, "FindContainerSceneByPath", 1);
    if (!find_fn) return NULL;

    const char *paths[3] = { "Game", "SystemOverlay", "TopMenu" };
    for (int i = 0; i < 3; i++) {
        MonoString *ms = mono_string_new(g_dom, paths[i]);
        if (!ms) continue;
        void *args[1] = { ms };
        MonoObject *exc = NULL;
        MonoObject *scene = mono_runtime_invoke(find_fn, NULL, args, &exc);
        if (exc || !scene) continue;
        MonoClass *sc_cls = mono_class_from_name(g_pui, "Sce.PlayStation.PUI", "Scene");
        MonoObject *root = get_prop_obj(sc_cls, scene, "RootWidget");
        if (root) return root;
    }
    return NULL;
}

void *elf_main(void *arg) {
    (void)arg;
    g_dom = mono_get_root_domain();
    if (!g_dom) return NULL;
    mono_thread_attach(g_dom);

    MonoAssembly *a_pui = mono_domain_assembly_open(g_dom, "Sce.PlayStation.PUI.dll");
    MonoAssembly *a_app = mono_domain_assembly_open(g_dom, "Sce.Vsh.ShellUI.AppSystem.dll");
    if (!a_pui || !a_app) return NULL;
    g_pui = mono_assembly_get_image(a_pui);
    g_app = mono_assembly_get_image(a_app);
    if (!g_pui || !g_app) return NULL;

    MonoObject *root = find_scene_root();
    if (!root) return NULL;

    MonoClass *w_cls = mono_class_from_name(g_pui, "Sce.PlayStation.PUI.UI2", "Widget");
    MonoClass *p_cls = mono_class_from_name(g_pui, "Sce.PlayStation.PUI.UI2", "Panel");
    MonoClass *l_cls = mono_class_from_name(g_pui, "Sce.PlayStation.PUI.UI2", "Label");
    if (!w_cls || !p_cls || !l_cls) return NULL;

    MonoObject *panel = mono_object_new(g_dom, p_cls);
    MonoObject *label = mono_object_new(g_dom, l_cls);
    if (!panel || !label) return NULL;
    mono_runtime_object_init(panel);
    mono_runtime_object_init(label);

    uint32_t h_panel = mono_gchandle_new(panel, 1);
    uint32_t h_label = mono_gchandle_new(label, 1);

    MonoObject *bg_col = create_uicolor(0.0f, 0.0f, 0.0f, 0.72f);
    MonoObject *fg_col = create_uicolor(1.0f, 1.0f, 1.0f, 1.0f);
    MonoObject *font = create_uifont(32);

    /* Bottom-Center cinematic subtitle box (1920x1080 virtual PUI space) */
    float px = 260.0f, py = 930.0f, pw = 1400.0f, ph = 84.0f;
    float lx = 20.0f, ly = 12.0f, lw = 1360.0f, lh = 60.0f;
    int halign = 1, valign = 1;
    uint8_t vis_false = 0, vis_true = 1;

    set_prop_obj(p_cls, panel, "Name", mono_string_new(g_dom, "ArabiVisionPanel"));
    set_prop_val(p_cls, panel, "X", &px);
    set_prop_val(p_cls, panel, "Y", &py);
    set_prop_val(p_cls, panel, "Width", &pw);
    set_prop_val(p_cls, panel, "Height", &ph);
    if (bg_col) set_prop_obj(p_cls, panel, "BackgroundColor", mono_object_unbox(bg_col));
    set_prop_val(p_cls, panel, "Visible", &vis_false);

    set_prop_obj(l_cls, label, "Name", mono_string_new(g_dom, "ArabiVisionLabel"));
    set_prop_val(l_cls, label, "X", &lx);
    set_prop_val(l_cls, label, "Y", &ly);
    set_prop_val(l_cls, label, "Width", &lw);
    set_prop_val(l_cls, label, "Height", &lh);
    set_prop_val(l_cls, label, "HorizontalAlignment", &halign);
    set_prop_val(l_cls, label, "VerticalAlignment", &valign);
    if (font) set_prop_obj(l_cls, label, "Font", mono_object_unbox(font));
    if (fg_col) set_prop_obj(l_cls, label, "TextColor", mono_object_unbox(fg_col));
    set_prop_obj(l_cls, label, "Text", mono_string_new(g_dom, ""));

    MonoMethod *append_m = mono_class_get_method_from_name(w_cls, "AppendChild", 1);
    if (append_m) {
        MonoObject *exc = NULL;
        void *a1[1] = { label };
        mono_runtime_invoke(append_m, panel, a1, &exc);
        void *a2[1] = { panel };
        mono_runtime_invoke(append_m, root, a2, &exc);
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct timeval tv = { 2, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(VISION_UDP_PORT);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            char buf[2048];
            for (;;) {
                ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, NULL, NULL);
                if (n < 0) continue;
                buf[n] = '\0';
                if (n == 0 || buf[0] == '\0') {
                    set_prop_obj(l_cls, label, "Text", mono_string_new(g_dom, ""));
                    set_prop_val(p_cls, panel, "Visible", &vis_false);
                } else {
                    set_prop_obj(l_cls, label, "Text", mono_string_new(g_dom, buf));
                    set_prop_val(p_cls, panel, "Visible", &vis_true);
                }
            }
        }
        close(fd);
    }

    mono_gchandle_free(h_label);
    mono_gchandle_free(h_panel);
    return NULL;
}
