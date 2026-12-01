// Entrada de la APK (NativeActivity): espera la ventana, manda stdout a <datos>/log.txt y
// arranca el juego en su propio hilo. El hilo de android_main sigue atendiendo a Android y traduce
// el mando de la Flip a botones de la Switch.

#include <mutex>
#include <vector>
#include <android/input.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "loader/crash.h"
#include "loader/run.h"
#include "nnsdk/host.h"
#include "nnsdk/rutas.h"
#include "nnsdk/touch_layout.h"

namespace {

// <datos>: la carpeta del juego que eligió el usuario en la pantalla de inicio (SetupActivity, files/carpeta.txt).
std::string g_data;
RunConfig g_cfg;

// El log pasa por una tubería de 1 MB que vacía un hilo propio ("LogSD"). Antes cada printf escribía en la SD (FUSE →
// MediaProvider → exFAT) desde el hilo que lo hacía, y con <datos>/registro línea a línea: ~100 escrituras por segundo
// desde el executor, el hilo del juego (las instantáneas del vigilante, 100 líneas) y el del audio. Cuando la SD se
// atascaba (guardando pipelines.bin, 4-7 s) esos hilos esperaban con ella: de 30 a 1-3 fps y el audio a saltos con el
// juego quieto. Ahora solo espera si la tubería se llena (~100 s del log normal). <datos>/log_directo: como antes.
int g_log_file = -1;  // log.txt
int g_log_pipe = -1;  // extremo de lectura de la tubería
std::atomic<uint64_t> g_log_read{0}, g_log_written{0};  // bytes que LogSD sacó de la tubería y que ya escribió

void write_all(int fd, const char* p, ssize_t n) {
    while (n > 0) {
        const ssize_t w = write(fd, p, static_cast<size_t>(n));
        if (w > 0) {
            p += w;
            n -= w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            return;  // SD llena o quitada: se pierde
        }
    }
}

void* log_writer(void*) {
    pthread_setname_np(pthread_self(), "LogSD");
    static char buffer[1 << 16];
    for (;;) {
        const ssize_t n = read(g_log_pipe, buffer, sizeof buffer);
        if (n > 0) {
            g_log_read += static_cast<uint64_t>(n);
            write_all(g_log_file, buffer, n);
            g_log_written += static_cast<uint64_t>(n);
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
            if (errno == EAGAIN) usleep(1000);  // drain_log_pipe la dejó sin bloqueo: el proceso está saliendo
        } else {
            return nullptr;
        }
    }
}

// Tras un crash, antes de _exit (async-signal-safe): que lo que quede en la tubería llegue al fichero. Lo normal es que
// LogSD lo vacíe en unos ms (y así queda en orden): se le esperan hasta 300 ms. Si está atascado con la SD, se vacía
// desde aquí (sin bloquear; el trozo que tenga LogSD a medias puede quedar después o perderse).
void drain_log_pipe() {
    const timespec step{0, 5 * 1000 * 1000};
    for (int k = 0, quiet = 0; k < 60; k++) {
        int pending = 0;
        const bool empty = ioctl(g_log_pipe, FIONREAD, &pending) == 0 && pending == 0 && g_log_read == g_log_written;
        if (empty && ++quiet == 2) return;  // dos veces seguidas: LogSD no tiene nada entre manos
        if (!empty) quiet = 0;
        nanosleep(&step, nullptr);
    }
    const int flags = fcntl(g_log_pipe, F_GETFL);
    if (flags >= 0) fcntl(g_log_pipe, F_SETFL, flags | O_NONBLOCK);
    char buffer[4096];
    for (int k = 0; k < 4096; k++) {  // como mucho 16 MB
        const ssize_t n = read(g_log_pipe, buffer, sizeof buffer);
        if (n <= 0) break;
        write_all(g_log_file, buffer, n);
    }
}

// stdout (y luego stderr) pasa a ser la tubería; el fichero lo escribe log_writer. false: sigue escribiendo directo.
bool start_log_pipe() {
    fflush(stdout);
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) return false;
    fcntl(p[1], F_SETPIPE_SZ, 1 << 20);  // si no se puede, se queda en 64 KB
    const int file = dup(fileno(stdout));
    pthread_t thread;
    g_log_file = file;
    g_log_pipe = p[0];
    if (file < 0 || pthread_create(&thread, nullptr, log_writer, nullptr) != 0) {
        if (file >= 0) close(file);
        close(p[0]);
        close(p[1]);
        g_log_file = g_log_pipe = -1;
        return false;
    }
    pthread_detach(thread);
    dup2(p[1], fileno(stdout));
    close(p[1]);
    g_crash_log_drain = drain_log_pipe;
    return true;
}
NnsdkInput g_input;
uint64_t g_key_buttons = 0, g_axis_buttons = 0;
int32_t g_phys_sticks[4] = {};  // sticks del mando físico; publish() les suma los virtuales

// Bits de nn::hid::NpadButton.
enum : uint64_t {
    kA = 1 << 0, kB = 1 << 1, kX = 1 << 2, kY = 1 << 3, kStickL = 1 << 4, kStickR = 1 << 5, kL = 1 << 6, kR = 1 << 7,
    kZL = 1 << 8, kZR = 1 << 9, kPlus = 1 << 10, kMinus = 1 << 11, kLeft = 1 << 12, kUp = 1 << 13, kRight = 1 << 14,
    kDown = 1 << 15, kStickLLeft = 1 << 16, kStickLUp = 1 << 17, kStickLRight = 1 << 18, kStickLDown = 1 << 19,
    kStickRLeft = 1 << 20, kStickRUp = 1 << 21, kStickRRight = 1 << 22, kStickRDown = 1 << 23,
};

// Dos formas de leer los botones. Por nombre: el botón que Android llama A es la A de la consola original. Por posición: en un mando
// de Xbox BUTTON_A es el de abajo, que en la consola original es la B.
// La Flip 2 tiene dos modos de mando (se cambian en los ajustes rápidos) y se usan los dos: en los dos, cada botón va
// donde está en la consola original (el de abajo, la B: saltar). Su mando (USB 2022:3002) se llama "Xbox Wireless Controller" EN LOS
// DOS MODOS y conserva el id; lo que cambia es la tecla que manda cada botón: en modo Xbox el de abajo manda BUTTON_A (por
// posición) y en modo Retro manda BUTTON_B (por nombre). El modo lo apunta su servicio de mapeo (com.rp.mapping, al
// elegir el mando "X-Box", "Retro Gamepad" o "None") en la propiedad persist.sys.gamepad.type: 1, 0 o 2. Antes se elegía
// por el nombre del mando y en modo Retro los botones salían cruzados (el de abajo hacía de A).
// Cualquier otro mando, y las teclas que inyecta adb: por posición, que es como Android entrega los mandos (BUTTON_A es el
// botón de abajo también en los mandos de otras consolas). La consola sin esa propiedad (otro firmware): por nombre solo
// si su mando se presenta como el del modo Retro (2022:3001, "Retroid Pocket Controller").
// <datos>/botones_xbox y <datos>/botones_retro (en vivo) fuerzan una u otra para todos.
int forced_layout() {  // 1: Xbox (por posición), 0: Retro (por nombre), -1: sin forzar
    static int checks = 0, forced = -1;
    if (checks++ % 32 == 0)
        forced = access((g_data + "/botones_xbox").c_str(), F_OK) == 0 ? 1 : access((g_data + "/botones_retro").c_str(), F_OK) == 0 ? 0 : -1;
    return forced;
}
struct PadInfo {
    std::string name;
    int vendor = 0, product = 0;
    int layout = -1;  // el último elegido (para avisar en el log cuando cambia)
};
// Sin JNI (FindClass desde el hilo de entrada crashea en algunos dispositivos): los mandos externos llegan por
// posición (Xbox), que es lo que ya se supone más abajo. El modo de la Flip se lee de la propiedad del sistema y los
// archivos <datos>/botones_xbox y botones_retro siguen forzando el mapa.
PadInfo device_info(ANativeActivity*, int32_t) {
    return PadInfo{};  // sin JNI: nombre y vendor desconocidos, se aplica el mapa Xbox por defecto
}
// El modo del mando de la Retroid (persist.sys.gamepad.type): 1 Xbox, 0 Retro, 2 ninguno; -1 si no existe la propiedad.
int retroid_pad_mode() {
    char value[PROP_VALUE_MAX] = "";
    return __system_property_get("persist.sys.gamepad.type", value) > 0 ? atoi(value) : -1;
}
constexpr int kRetroidVendor = 0x2022;
// true: los botones de ese mando se leen por posición (Xbox). Se mira en cada tecla: el modo de la Flip cambia con el
// juego abierto y sin que el mando cambie de id.
bool xbox_layout(ANativeActivity* activity, int32_t device) {
    static std::map<int32_t, PadInfo> pads;
    auto it = pads.find(device);
    if (it == pads.end()) it = pads.emplace(device, device > 0 ? device_info(activity, device) : PadInfo{}).first;
    PadInfo& pad = it->second;
    const int forced = forced_layout();
    // El mando de la consola. El sistema de la Retroid vuelve a crear los mandos externos como dispositivos suyos, con
    // el vendor de la consola (un DualSense por Bluetooth llega como 2022:3001 "DualSense Wireless Controller") pero
    // con sus botones por posición, sin el cambio del modo Retro: lo que distingue al de la consola es el nombre,
    // "Retroid Pocket Controller", o "Xbox Wireless Controller" 2022:3002 (modo Xbox, o recién pasado a Retro sin
    // volver a enumerarse).
    const bool console = pad.vendor == kRetroidVendor &&
                         (strcasestr(pad.name.c_str(), "retroid") ||
                          (pad.product == 0x3002 && strcasestr(pad.name.c_str(), "xbox wireless controller")));
    const int mode = console ? retroid_pad_mode() : -1;
    bool xbox;
    const char* why;
    if (forced >= 0) xbox = forced == 1, why = "forzado por <datos>/botones_xbox o botones_retro";
    else if (!console) xbox = true, why = "no es el mando de la consola: los externos llegan por posición";
    else if (mode == 1) xbox = true, why = "modo Xbox de la consola";
    else if (mode == 0) xbox = false, why = "modo Retro de la consola";
    else  // sin la propiedad (otro firmware): en modo Retro el mando se presenta como 2022:3001 "Retroid Pocket Controller"
        xbox = !strcasestr(pad.name.c_str(), "retroid"), why = "por cómo se presenta el mando de la consola";
    if (pad.layout != static_cast<int>(xbox)) {
        printf("[entrada] mando %d \"%s\" (%04x:%04x): botones %s (%s)\n", device, pad.name.c_str(), pad.vendor, pad.product,
               xbox ? "por posición, como un mando de Xbox" : "por nombre, como la consola original", why);
        fflush(stdout);  // que se vea en el log al momento: es lo primero que se mira si los botones salen cruzados
        // Con otra lectura a medio pulsar, el botón se quedaría puesto: los cuatro, fuera.
        if (pad.layout >= 0) g_key_buttons &= ~(kA | kB | kX | kY);
        pad.layout = xbox;
    }
    return xbox;
}
uint64_t button_for(int32_t keycode, bool xbox) {
    switch (keycode) {
        case AKEYCODE_BUTTON_A: return xbox ? kB : kA;
        case AKEYCODE_BUTTON_B: return xbox ? kA : kB;
        case AKEYCODE_BUTTON_X: return xbox ? kY : kX;
        case AKEYCODE_BUTTON_Y: return xbox ? kX : kY;
        case AKEYCODE_BUTTON_L1: return kL;
        case AKEYCODE_BUTTON_R1: return kR;
        case AKEYCODE_BUTTON_L2: return kZL;
        case AKEYCODE_BUTTON_R2: return kZR;
        case AKEYCODE_BUTTON_THUMBL: return kStickL;
        case AKEYCODE_BUTTON_THUMBR: return kStickR;
        case AKEYCODE_BUTTON_START: return kPlus;
        case AKEYCODE_BUTTON_SELECT:
        case AKEYCODE_BACK: return kMinus;
        case AKEYCODE_DPAD_UP: return kUp;
        case AKEYCODE_DPAD_DOWN: return kDown;
        case AKEYCODE_DPAD_LEFT: return kLeft;
        case AKEYCODE_DPAD_RIGHT: return kRight;
        default: return 0;
    }
}

int32_t to_stick(float v) { return static_cast<int32_t>(std::lround(std::fmax(-1.0f, std::fmin(1.0f, v)) * 32767.0f)); }

uint64_t g_auto_buttons = 0;  // DEPURACIÓN: autojuego (NIER_AUTOJUEGO)
// El jugador tocó el mando físico: el autojuego se retira para siempre (las teclas que inyecta adb vienen del
// dispositivo virtual, id < 0, y no cuentan).
std::atomic<bool> g_player_took_over{false};

// --- Controles táctiles en pantalla ---
// Un dedo puede estar en un control, en el panel del HUD o no estar asignado (se ignoran los dedos que sobran). Todo lo
// que publish() lee desde otros hilos es atómico; las tablas de dedos las toca solo el hilo de Android.
constexpr int kHudOwner = -2;
constexpr int kGameTouchOwner = -3;  // dedo que va a la pantalla táctil del juego (nn::hid)
constexpr int kMaxTouchPointers = 16;
struct TouchPointer {
    int32_t id = -1;
    int control = -1;  // nnsdk::touch::Control, kHudOwner, kGameTouchOwner o -1 (libre)
    int slot = -1;     // ranura 0..15 cuando control == kGameTouchOwner
};
bool g_touch_enabled = true;  // <datos>/sin_touch, leído al arrancar; si existe, los controles no se muestran
std::atomic<bool> g_touch_shown{false};
std::atomic<uint64_t> g_touch_held{0}, g_touch_buttons{0};
std::atomic<int32_t> g_touch_sticks[4] = {};
TouchPointer g_touch_pointers[kMaxTouchPointers];
int64_t g_last_gamepad_check_ns = 0;

// Disposición editable desde el panel: el loader mueve los controles con un dedo y los escala con dos. La copia viva se
// publica en memoria (publish_touch_layout) y solo se escribe <datos>/touch_layout.txt al soltar o con el botón SAVE.
nnsdk::touch::LayoutConfig g_touch_layout_cfg;
struct LayoutEditor {
    int control = nnsdk::touch::kNone;
    int group = nnsdk::touch::kGroupNone;
    int32_t pointer = -1, second = -1;
    float sx = 0, sy = 0;  // donde se posó el dedo: hasta que se mueva de verdad, no se toca el control
    float px = 0, py = 0, qx = 0, qy = 0;  // posiciones actuales (para la pinza)
    float dx = 0, dy = 0;  // desplazamiento entre el dedo y el centro del grupo
    float pinch_last = 0;
    float alpha_y_last = 0;  // altura media de los dos dedos: arriba/abajo cambia la opacidad del grupo
    bool moved = false;
};
LayoutEditor g_layout_editor;
// El último control (o grupo) tocado sigue elegido mientras el editor está abierto: los botones A-/A+ saben así a qué
// control afectan, aunque ya se haya levantado el dedo.
int g_selected_group = nnsdk::touch::kGroupNone;
int g_selected_control = nnsdk::touch::kNone;

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
}

// Un mando físico se detecta por sus eventos, sin JNI: FindClass/GetObjectClass desde el hilo de android_main
// crashea en algunos dispositivos. Al primer evento de mando los controles en pantalla se esconden; vuelven cuando
// han pasado 2 s sin eventos (el mando se soltó o se quitó).
std::atomic<int64_t> g_last_pad_event_ns{0};

// Ranuras de la pantalla táctil del juego: los dedos que no tocan controles ni el HUD se publican en g_input.
struct HidTouchSlot {
    bool used = false;
    bool ending = false;
    int64_t end_ns = 0;
};
HidTouchSlot g_hid_slots[16];

void take_over(AInputEvent* event) {
    if (AInputEvent_getDeviceId(event) <= 0) return;
    // Solo un botón pulsado o un stick movido de verdad: el mando de la Flip manda eventos de ejes en reposo, y eso
    // paraba el paseo automático nada más empezar.
    const bool key = AInputEvent_getType(event) == AINPUT_EVENT_TYPE_KEY && AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN;
    // (la pantalla táctil también manda eventos de movimiento, con X e Y en píxeles: solo cuentan los de un joystick)
    const bool stick = AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
                       (AInputEvent_getSource(event) & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK &&
                       (std::fabs(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_X, 0)) > 0.5f ||
                        std::fabs(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_Y, 0)) > 0.5f ||
                        std::fabs(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_Z, 0)) > 0.5f ||
                        std::fabs(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_RZ, 0)) > 0.5f);
    if (!key && !stick) return;
    g_last_pad_event_ns.store(now_ns(), std::memory_order_relaxed);
    if (g_player_took_over.exchange(true)) return;
    g_auto_buttons = 0;
    printf("[entrada] el jugador toma el mando: autojuego desactivado\n");
}

// DEPURACIÓN: grabación del mando. Con <datos>/grabar al arrancar, cada cambio (botones y sticks) se apunta con su
// segundo desde el arranque en <datos>/grabacion.txt ("t botones lx ly rx ry"); un hilo lo escribe cada segundo, así
// ningún evento espera a la SD. Con <datos>/reproducir al arrancar, se vuelve a tocar igual desde el arranque (para
// repetir una sesión del jugador en las pruebas). Tocar el mando físico durante la reproducción la para.
const auto g_boot = std::chrono::steady_clock::now();
bool g_recording = false, g_replaying = false;
std::mutex g_rec_mutex;
std::string g_rec_buffer;
uint64_t g_rec_last_buttons = ~0ull;
int32_t g_rec_last_sticks[4] = {};

double since_boot() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_boot).count(); }

void record_input() {
    if (!g_recording || g_replaying) return;
    std::lock_guard lock(g_rec_mutex);
    const uint64_t buttons = g_input.buttons;
    int32_t sticks[4];
    for (int k = 0; k < 4; k++) sticks[k] = g_input.sticks[k];
    if (buttons == g_rec_last_buttons && memcmp(g_rec_last_sticks, sticks, sizeof sticks) == 0) return;
    g_rec_last_buttons = buttons;
    memcpy(g_rec_last_sticks, sticks, sizeof sticks);
    char line[96];
    snprintf(line, sizeof line, "%.3f %llx %d %d %d %d\n", since_boot(), static_cast<unsigned long long>(buttons), sticks[0],
             sticks[1], sticks[2], sticks[3]);
    g_rec_buffer += line;
}

void publish() {
    const bool touch = g_touch_shown.load(std::memory_order_relaxed);
    g_input.buttons = g_key_buttons | g_axis_buttons | g_auto_buttons |
                      (touch ? g_touch_buttons.load(std::memory_order_relaxed) : 0);
    for (int k = 0; k < 4; k++) {
        const int32_t v = g_phys_sticks[k] + (touch ? g_touch_sticks[k].load(std::memory_order_relaxed) : 0);
        g_input.sticks[k] = std::clamp(v, -32767, 32767);
    }
    record_input();
}

// --- Controles táctiles: estado compartido con el presentador ---
// bits de stick que hacen de botón para nn::hid (los que ya calcula el mando físico en el evento de ejes).
uint64_t touch_stick_bits() {
    const int32_t lx = g_touch_sticks[0].load(std::memory_order_relaxed);
    const int32_t ly = g_touch_sticks[1].load(std::memory_order_relaxed);
    const int32_t rx = g_touch_sticks[2].load(std::memory_order_relaxed);
    const int32_t ry = g_touch_sticks[3].load(std::memory_order_relaxed);
    uint64_t b = 0;
    if (lx < -16000) b |= kStickLLeft;
    if (lx > 16000) b |= kStickLRight;
    if (ly > 16000) b |= kStickLUp;    // y positivo arriba en la Switch
    if (ly < -16000) b |= kStickLDown;
    if (rx < -16000) b |= kStickRLeft;
    if (rx > 16000) b |= kStickRRight;
    if (ry > 16000) b |= kStickRUp;
    if (ry < -16000) b |= kStickRDown;
    return b;
}

void refresh_touch_visual() {
    const bool shown = g_touch_shown.load(std::memory_order_relaxed);
    const uint64_t bits = shown ? g_touch_held.load(std::memory_order_relaxed) | touch_stick_bits() : 0;
    g_touch_buttons.store(bits, std::memory_order_release);
    g_input.touch_buttons.store(bits, std::memory_order_release);
    for (int k = 0; k < 4; k++)
        g_input.touch_sticks[k].store(shown ? g_touch_sticks[k].load(std::memory_order_relaxed) : 0,
                                      std::memory_order_release);
}

void touch_changed() {
    refresh_touch_visual();
    g_input.touch_controls_serial.fetch_add(1, std::memory_order_release);
    publish();
}

void toggle_hud_panel() {
    static uint32_t gestures = 0;
    g_input.hud_gesture = static_cast<uint64_t>(g_input.touch_serial.load(std::memory_order_relaxed)) << 32 | ++gestures;
    printf("[entrada] panel del HUD (BACK/M)\n");
    fflush(stdout);
}

void latch_touch(uint64_t bit) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    g_input.latched |= bit;
    g_input.latched_until_ns = int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec + 60'000'000;  // ~4 frames
}

// El presentador publica el tamaño del swapchain. Usar ANativeWindow directamente desplazaba los controles en el POCO
// X3 Pro (la ventana y el surface no tienen por qué coincidir); si aún no hay swapchain, se usa la ventana.
float window_w(android_app* app) {
    const uint32_t v = g_input.touch_view_width.load(std::memory_order_acquire);
    return v ? static_cast<float>(v)
             : (app && app->window ? static_cast<float>(ANativeWindow_getWidth(app->window)) : 1920.0f);
}
float window_h(android_app* app) {
    const uint32_t v = g_input.touch_view_height.load(std::memory_order_acquire);
    return v ? static_cast<float>(v)
             : (app && app->window ? static_cast<float>(ANativeWindow_getHeight(app->window)) : 1080.0f);
}

// AMotionEvent y el swapchain del POCO X3 Pro tienen el mismo tamaño (2306x1080 en el log): no hay que girar nada.
// El currentTransform del surface solo describe la rotación física del panel; aplicarla aquí desplazaba los dedos.
void view_xy(android_app* app, float x, float y, float& vx, float& vy) {
    const float w = window_w(app), h = window_h(app);
    vx = std::clamp(x, 0.0f, std::max(0.0f, w - 1.0f));
    vy = std::clamp(y, 0.0f, std::max(0.0f, h - 1.0f));
    static int logged = 0;
    if (logged++ < 3) {
        printf("[entrada] view %gx%g rot %u: %.0f,%.0f -> %.0f,%.0f\n", w, h,
               g_input.touch_view_rotation.load(std::memory_order_acquire), x, y, vx, vy);
        fflush(stdout);
    }
}

nnsdk::touch::Layout touch_layout(android_app* app) {
    return nnsdk::touch::make_layout(window_w(app), window_h(app), &g_touch_layout_cfg);
}

void save_touch_layout() {
    const std::string path = nnsdk::touch::layout_config_path();
    const bool ok = nnsdk::touch::save_layout_config(path.c_str(), g_touch_layout_cfg);
    g_input.touch_layout_save_result.store(ok ? 1 : -1, std::memory_order_release);
    g_input.touch_controls_serial.fetch_add(1, std::memory_order_release);  // refresca el botón SAVE/SAVED/ERROR
    if (ok) {
        printf("[entrada] disposición táctil guardada: %s\n", path.c_str());
    } else {
        printf("[entrada] no se pudo guardar la disposición táctil: %s\n", path.c_str());
    }
    fflush(stdout);
}

// Publica la configuración viva para el presentador. Es memoria compartida del proceso, no disco: se puede llamar en
// cada MOVE sin que el editor se arrastre.
void publish_touch_layout() {
    g_input.touch_layout_save_result.store(0, std::memory_order_release);  // cualquier cambio oculta SAVED/ERROR
    auto& serial = g_input.touch_layout_shared_serial;
    serial.fetch_add(1, std::memory_order_release);  // impar: escribiendo
    g_input.touch_global_alpha.store(g_touch_layout_cfg.global_alpha, std::memory_order_relaxed);
    for (int i = 0; i < nnsdk::touch::kCount; i++) {
        const nnsdk::touch::LayoutEntry& e = g_touch_layout_cfg.e[i];
        g_input.touch_layout_slots[i].x.store(e.x, std::memory_order_relaxed);
        g_input.touch_layout_slots[i].y.store(e.y, std::memory_order_relaxed);
        g_input.touch_layout_slots[i].scale.store(e.scale, std::memory_order_relaxed);
        g_input.touch_layout_slots[i].alpha.store(e.alpha, std::memory_order_relaxed);
    }
    serial.fetch_add(1, std::memory_order_release);  // par: estable
    g_input.touch_layout_serial.fetch_add(1, std::memory_order_release);
}

void reset_layout_editor() { g_layout_editor = LayoutEditor{}; }

void clear_layout_selection() {
    g_selected_group = nnsdk::touch::kGroupNone;
    g_selected_control = nnsdk::touch::kNone;
    g_input.touch_selected_group.store(g_selected_group, std::memory_order_release);
    g_input.touch_controls_serial.fetch_add(1, std::memory_order_release);
}

void reset_touch_layout_now() {
    reset_layout_editor();
    clear_layout_selection();
    g_touch_layout_cfg = nnsdk::touch::LayoutConfig{};
    g_input.touch_size_delta.store(0, std::memory_order_release);
    g_input.touch_alpha_delta.store(0, std::memory_order_release);
    unlink(nnsdk::touch::layout_config_path().c_str());
    unlink((nnsdk::touch::layout_config_path() + ".tmp").c_str());
    publish_touch_layout();
    printf("[entrada] disposición táctil restablecida\n");
    fflush(stdout);
}

// Al salir del editor (soltar el último dedo, cancelar o apagar el interruptor) se guarda lo que se haya movido.
void finish_layout_editor() {
    if (g_layout_editor.moved) save_touch_layout();
    reset_layout_editor();
}

// Cerrar el editor sin abrir el panel: guarda si quedó algún movimiento pendiente y devuelve los controles al juego.
void exit_touch_layout_editor() {
    finish_layout_editor();
    clear_layout_selection();
    g_input.touch_layout_edit.store(0, std::memory_order_release);
    g_input.touch_layout_save_result.store(0, std::memory_order_release);
    g_input.touch_controls_serial.fetch_add(1, std::memory_order_release);
    printf("[entrada] editor de controles cerrado\n");
    fflush(stdout);
}

void apply_touch_size(int steps) {
    if (!steps) return;
    const float factor = std::pow(1.1f, static_cast<float>(steps));
    for (int i = 0; i < nnsdk::touch::kCount; i++)
        g_touch_layout_cfg.e[i].scale = nnsdk::touch::clip_scale(g_touch_layout_cfg.e[i].scale * factor);
    publish_touch_layout();
    save_touch_layout();
}

// +1 = 10 % más transparente, -1 = 10 % más opaco. Se aplica a todos los controles (panel) o al grupo elegido (editor).
void apply_touch_alpha(int steps) {
    if (!steps) return;
    g_touch_layout_cfg.global_alpha = nnsdk::touch::clip_alpha(
        g_touch_layout_cfg.global_alpha * std::pow(0.9f, static_cast<float>(steps)));
    publish_touch_layout();
    save_touch_layout();
}

void apply_selected_group_alpha(int steps) {
    if (!steps || g_selected_group == nnsdk::touch::kGroupNone) return;
    const float factor = std::pow(0.9f, static_cast<float>(steps));
    nnsdk::touch::alpha_group(g_touch_layout_cfg, g_selected_group, factor);
    publish_touch_layout();
    save_touch_layout();
}

float editor_pinch() {
    const auto& e = g_layout_editor;
    return std::sqrt((e.px - e.qx) * (e.px - e.qx) + (e.py - e.qy) * (e.py - e.qy));
}

void layout_edit_down(android_app* app, int32_t id, float x, float y) {
    auto& e = g_layout_editor;
    if (e.pointer < 0) {
        const nnsdk::touch::EditorButtons buttons = nnsdk::touch::editor_buttons(window_w(app), window_h(app));
        if (nnsdk::touch::in_rect(buttons.alpha_less, x, y)) {
            apply_selected_group_alpha(1);
            return;
        }
        if (nnsdk::touch::in_rect(buttons.alpha_more, x, y)) {
            apply_selected_group_alpha(-1);
            return;
        }
        if (nnsdk::touch::in_rect(buttons.save, x, y)) {
            save_touch_layout();
            return;
        }
        if (nnsdk::touch::in_rect(buttons.reset, x, y)) {
            reset_touch_layout_now();
            return;
        }
        if (nnsdk::touch::in_rect(buttons.exit, x, y)) {
            exit_touch_layout_editor();
            return;
        }
        const int c = nnsdk::touch::nearest_control(touch_layout(app), x, y, std::max(140.0f, window_h(app) * 0.10f));
        if (c < 0) return;
        const int group = nnsdk::touch::editor_group(c);
        float cx = 0, cy = 0;
        nnsdk::touch::group_center(touch_layout(app), group, cx, cy);
        e.control = c;
        e.group = group;
        g_selected_control = c;
        g_selected_group = group;
        g_input.touch_selected_group.store(group, std::memory_order_release);
        g_input.touch_controls_serial.fetch_add(1, std::memory_order_release);  // resalta el grupo elegido
        e.pointer = id;
        e.sx = e.px = x;
        e.sy = e.py = y;
        e.dx = cx - x;  // conservar el desplazamiento: un toque no debe hacer saltar el grupo al dedo
        e.dy = cy - y;
        e.moved = false;
        e.pinch_last = 0;
    } else if (e.second < 0 && id != e.pointer) {
        e.second = id;
        e.qx = x;
        e.qy = y;
        e.pinch_last = std::max(20.0f, editor_pinch());
        e.alpha_y_last = (e.py + e.qy) * 0.5f;
    }
}

void layout_edit_move(android_app* app, int32_t id, float x, float y) {
    auto& e = g_layout_editor;
    if (e.group == nnsdk::touch::kGroupNone) return;
    const float w = window_w(app), h = window_h(app);
    if (id == e.pointer) {
        e.px = x, e.py = y;
        // Con dos dedos, la altura media es la que manda en la opacidad: mover el primero no debe cambiarla.
        if (e.second >= 0) e.alpha_y_last = (e.py + e.qy) * 0.5f;
        // Umbral de 12 px: al posar el dedo (o al dudar) no se mueve nada, solo al arrastrar de verdad.
        if (!e.moved && std::sqrt((x - e.sx) * (x - e.sx) + (y - e.sy) * (y - e.sy)) < 12.0f) return;
        e.moved = true;
        nnsdk::touch::move_group(g_touch_layout_cfg, touch_layout(app), e.group, x + e.dx, y + e.dy, w, h);
    } else if (id == e.second) {
        e.qx = x, e.qy = y;
        const float pinch = editor_pinch();
        if (e.pinch_last > 0.0f && pinch > 0.0f) {
            e.moved = true;
            nnsdk::touch::scale_group(g_touch_layout_cfg, touch_layout(app), e.group, pinch / e.pinch_last, w, h);
            e.pinch_last = pinch;
        }
        // Los dos dedos juntos arriba/abajo cambian la opacidad del grupo; una pinza simétrica no la toca.
        const float avg_y = (e.py + e.qy) * 0.5f;
        const float dy = avg_y - e.alpha_y_last;
        if (std::abs(dy) >= 1.5f) {
            e.moved = true;
            const float factor = std::clamp(1.0f + dy / 300.0f, 0.75f, 1.25f);
            nnsdk::touch::alpha_group(g_touch_layout_cfg, e.group, factor);
            e.alpha_y_last = avg_y;
        }
    } else {
        return;
    }
    publish_touch_layout();
}

void layout_edit_up(int32_t id) {
    const auto& e = g_layout_editor;
    if (id == e.pointer || id == e.second) finish_layout_editor();  // por si el último MOVE no llegó
}

TouchPointer* find_pointer(int32_t id) {
    for (auto& p : g_touch_pointers)
        if (p.id == id) return &p;
    return nullptr;
}

TouchPointer* free_pointer() {
    for (auto& p : g_touch_pointers)
        if (p.id < 0) return &p;
    return nullptr;
}

TouchPointer* hud_pointer() {
    for (auto& p : g_touch_pointers)
        if (p.control == kHudOwner) return &p;
    return nullptr;
}

uint64_t touch_point(float x, float y) {
    return static_cast<uint64_t>(static_cast<uint32_t>(std::lround(y))) << 32 |
           static_cast<uint32_t>(std::lround(x));
}

// El panel del HUD solo entiende un dedo: el primero que no toca un control se lo queda. Los demás se ignoran.
void hud_down(int32_t id, float x, float y) {
    TouchPointer* p = hud_pointer();
    if (!p) p = free_pointer();
    if (!p) return;
    p->id = id;
    p->control = kHudOwner;
    g_input.touch_start = touch_point(x, y);
    g_input.touch_last = g_input.touch_start.load(std::memory_order_relaxed);
    g_input.touch_state = 1;
    g_input.touch_serial++;  // lo último: quien lo lea ya tiene el toque entero
}

void hud_move(float x, float y) { g_input.touch_last = touch_point(x, y); }

void hud_end(float x, float y, uint32_t state) {
    g_input.touch_last = touch_point(x, y);
    g_input.touch_state = state;
}

// --- Pantalla táctil del juego (como dm_touch_set de nx2androidX) ---
int free_hid_slot() {
    for (int i = 0; i < 16; i++)
        if (!g_hid_slots[i].used) return i;
    return -1;
}

void refresh_hid_touch() {
    uint32_t n = 0;
    for (const auto& s : g_hid_slots)
        if (s.used) n++;
    g_input.hid_touch_count.store(n, std::memory_order_release);
    g_input.hid_touch_serial.fetch_add(1, std::memory_order_release);
}

void hid_touch_xy(android_app* app, int slot, float x, float y) {
    const float w = window_w(app), h = window_h(app);
    NnsdkTouchPoint& p = g_input.hid_touch_points[slot];
    p.x.store(std::clamp(static_cast<int32_t>(std::lround(x / w * 1280.0f)), 0, 1279), std::memory_order_relaxed);
    p.y.store(std::clamp(static_cast<int32_t>(std::lround(y / h * 720.0f)), 0, 719), std::memory_order_relaxed);
}

void game_touch_down(android_app* app, int32_t id, float x, float y) {
    TouchPointer* p = free_pointer();
    const int slot = free_hid_slot();
    if (!p || slot < 0) return;
    p->id = id;
    p->control = kGameTouchOwner;
    p->slot = slot;
    g_hid_slots[slot] = {};
    g_hid_slots[slot].used = true;
    NnsdkTouchPoint& t = g_input.hid_touch_points[slot];
    t.finger_id.store(slot, std::memory_order_relaxed);
    t.diameter_x.store(30, std::memory_order_relaxed);
    t.diameter_y.store(30, std::memory_order_relaxed);
    t.rotation_angle.store(0, std::memory_order_relaxed);
    hid_touch_xy(app, slot, x, y);
    t.attributes.store(1, std::memory_order_relaxed);  // Start
    refresh_hid_touch();
}

void game_touch_move(android_app* app, int slot, float x, float y) {
    if (slot < 0 || slot >= 16 || !g_hid_slots[slot].used) return;
    hid_touch_xy(app, slot, x, y);
    g_input.hid_touch_points[slot].attributes.store(0, std::memory_order_relaxed);
    refresh_hid_touch();
}

void game_touch_up(android_app* app, int slot, float x, float y) {
    if (slot < 0 || slot >= 16 || !g_hid_slots[slot].used) return;
    hid_touch_xy(app, slot, x, y);
    g_input.hid_touch_points[slot].attributes.store(2, std::memory_order_relaxed);  // End
    g_hid_slots[slot].ending = true;
    g_hid_slots[slot].end_ns = now_ns();
    refresh_hid_touch();
}

// Un End se deja visible ~80 ms para que el juego, que lee a 5 ms, no se lo pierda.
void hid_touch_flush() {
    const int64_t now = now_ns();
    bool changed = false;
    for (int i = 0; i < 16; i++) {
        if (!g_hid_slots[i].ending || now - g_hid_slots[i].end_ns < 80'000'000) continue;
        g_input.hid_touch_points[i].finger_id.store(-1, std::memory_order_relaxed);
        g_input.hid_touch_points[i].attributes.store(0, std::memory_order_relaxed);
        g_hid_slots[i] = {};
        changed = true;
    }
    if (changed) refresh_hid_touch();
}

void clear_game_touches() {
    for (auto& p : g_touch_pointers)
        if (p.control == kGameTouchOwner) p = {};
    for (int i = 0; i < 16; i++)
        if (g_hid_slots[i].used) game_touch_up(nullptr, i, 0, 0);
}

bool virtual_active() {
    if (g_touch_held.load(std::memory_order_relaxed)) return true;
    for (const auto& s : g_touch_sticks)
        if (s.load(std::memory_order_relaxed) != 0) return true;
    for (const auto& p : g_touch_pointers)
        if (p.control >= 0) return true;
    return false;
}

// Quita los dedos que estaban en controles. Los dedos del panel del HUD se dejan: siguen siendo suyos aunque se abra
// el panel o llegue un mando.
void clear_virtual(bool publish_now) {
    clear_game_touches();
    for (auto& p : g_touch_pointers)
        if (p.control >= 0) p = {};
    g_touch_held.store(0, std::memory_order_relaxed);
    for (auto& s : g_touch_sticks) s.store(0, std::memory_order_relaxed);
    refresh_touch_visual();
    g_input.touch_controls_serial.fetch_add(1, std::memory_order_release);
    if (publish_now) publish();
}

void press_control(int control) {
    const uint64_t bit = nnsdk::touch::npad_bit(control);
    if (!bit || (g_touch_held.fetch_or(bit, std::memory_order_relaxed) & bit)) return;
    latch_touch(bit);
    touch_changed();
}

void release_control(int control) {
    const uint64_t bit = nnsdk::touch::npad_bit(control);
    if (!bit || !(g_touch_held.fetch_and(~bit, std::memory_order_relaxed) & bit)) return;
    touch_changed();
}

void update_stick(android_app* app, int control, float x, float y) {
    const auto l = touch_layout(app);
    const bool left = control == nnsdk::touch::kLeftStick;
    const nnsdk::touch::Circle& c = left ? l.left_stick : l.right_stick;
    const int axis = left ? 0 : 2;
    const float limit = c.r * 0.95f;
    float dx = x - c.x, dy = y - c.y;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len > limit) {
        dx *= limit / len;
        dy *= limit / len;
    }
    const float dead = c.r * 0.10f;
    const float nx = len < dead ? 0.0f : dx / limit;
    const float ny = len < dead ? 0.0f : -dy / limit;  // en la Switch Y positivo es arriba
    const int32_t vx = to_stick(nx), vy = to_stick(ny);
    // Un cambio de menos de 128 (0,4 %) no merece ni publicarse ni redibujar el stick.
    if (std::abs(vx - g_touch_sticks[axis].load(std::memory_order_relaxed)) < 128 &&
        std::abs(vy - g_touch_sticks[axis + 1].load(std::memory_order_relaxed)) < 128)
        return;
    g_touch_sticks[axis].store(vx, std::memory_order_relaxed);
    g_touch_sticks[axis + 1].store(vy, std::memory_order_relaxed);
    touch_changed();
}

// Sin JNI: un mando se considera conectado mientras sigan llegando eventos suyos. Igual que nx2androidX, el evento
// del mando esconde los controles en pantalla; cuando dejan de llegar eventos (se soltó o desconectó) vuelven a aparecer.
bool gamepad_connected(ANativeActivity*) {
    const int64_t last = g_last_pad_event_ns.load(std::memory_order_relaxed);
    return last != 0 && now_ns() - last < 2'000'000'000LL;
}

void update_touch_controls(android_app* app) {
    printf("[entrada] update_touch_controls: entrando (actividad %p)\n", static_cast<void*>(app ? app->activity : nullptr));
    fflush(stdout);
    const bool pad = g_touch_enabled && gamepad_connected(app ? app->activity : nullptr);
    const bool want = g_touch_enabled && !pad;
    printf("[entrada] mando conectado: %s; touch_enabled %d; want %d\n", pad ? "sí" : "no", g_touch_enabled ? 1 : 0,
           want ? 1 : 0);
    fflush(stdout);
    if (g_input.hud_panel_open.load(std::memory_order_acquire) && virtual_active()) clear_virtual(true);
    if (want == g_touch_shown.exchange(want, std::memory_order_release)) return;
    if (!want) clear_virtual(false);  // con mando: sueltan los botones y los sticks antes de esconderlos
    g_input.touch_controls_visible.store(want ? 1 : 0, std::memory_order_release);
    g_input.touch_controls_serial.fetch_add(1, std::memory_order_release);
    refresh_touch_visual();
    publish();
    printf("[entrada] controles táctiles: %s\n", want ? "sí" : "no (mando conectado o sin_touch)");
    fflush(stdout);
}

void* recorder(void*) {
    const std::string file = g_data + "/grabacion.txt";
    if (FILE* f = fopen(file.c_str(), "w")) fclose(f);
    for (;;) {
        sleep(1);
        std::string chunk;
        {
            std::lock_guard lock(g_rec_mutex);
            chunk.swap(g_rec_buffer);
        }
        if (chunk.empty()) continue;
        if (FILE* f = fopen(file.c_str(), "a")) {
            fwrite(chunk.data(), 1, chunk.size(), f);
            fclose(f);
        }
    }
    return nullptr;
}

void* replayer(void*) {
    struct Event {
        double t;
        unsigned long long buttons;
        int32_t sticks[4];
    };
    std::vector<Event> events;
    if (FILE* f = fopen((g_data + "/grabacion.txt").c_str(), "r")) {
        Event e{};
        while (fscanf(f, "%lf %llx %d %d %d %d", &e.t, &e.buttons, &e.sticks[0], &e.sticks[1], &e.sticks[2], &e.sticks[3]) == 6)
            events.push_back(e);
        fclose(f);
    }
    printf("[entrada] reproducción: %zu eventos (%.0f s)\n", events.size(), events.empty() ? 0.0 : events.back().t);
    for (const Event& e : events) {
        const double wait = e.t - since_boot();
        if (wait > 0) usleep(static_cast<useconds_t>(wait * 1e6));
        if (g_player_took_over) {
            printf("[entrada] reproducción parada: el jugador tocó el mando\n");
            return nullptr;
        }
        for (int k = 0; k < 4; k++) g_phys_sticks[k] = e.sticks[k];
        g_auto_buttons = e.buttons;
        publish();
    }
    printf("[entrada] reproducción terminada\n");
    return nullptr;
}

// DEPURACIÓN: con NIER_AUTOJUEGO=<segundo>, desde ese segundo mantiene R (disparo de la unidad de vuelo) y
// mueve el stick izquierdo en zigzag, para que las pruebas lleguen lejos sin que el jugador muera.
void* autoplay(void*) {
    const double from = atof(getenv("NIER_AUTOJUEGO"));
    timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        usleep(50'000);
        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        const double t = (now.tv_sec - t0.tv_sec) + (now.tv_nsec - t0.tv_nsec) / 1e9;
        if (t < from) continue;
        if (g_player_took_over) return nullptr;
        g_auto_buttons = 1 << 7;  // R
        g_phys_sticks[0] = to_stick(0.7f * static_cast<float>(std::sin(t * 1.6)));
        g_phys_sticks[1] = to_stick(0.4f * static_cast<float>(std::sin(t * 0.7)));
        publish();
    }
    return nullptr;
}

// DEPURACIÓN: mientras exista <datos>/paseo, el personaje camina en zigzag y la cámara gira despacio (para medir el
// mundo abierto sin el jugador). Al quitar el fichero se sueltan los sticks; tocar el mando físico lo para del todo.
// DEPURACIÓN: <datos>/mando con "lx ly rx ry botones" (sticks de -1 a 1, botones en hex con los bits de NpadButton:
// 1 = A, 2 = B, 0x400 = +…): el mando lo pone ese fichero mientras exista (pruebas sin tocar la consola; un evento de
// entrada de adb cuenta como el jugador y pararía esto).
bool scripted_pad() {
    static const std::string file = g_data + "/mando";
    static bool active = false;
    FILE* f = fopen(file.c_str(), "r");
    if (!f) {
        if (active) {
            active = false;
            for (auto& s : g_phys_sticks) s = 0;
            g_auto_buttons = 0;
            publish();
            printf("[entrada] mando por fichero: no\n");
        }
        return false;
    }
    float v[4] = {};
    unsigned long long buttons = 0;
    const int n = fscanf(f, "%f %f %f %f %llx", &v[0], &v[1], &v[2], &v[3], &buttons);
    fclose(f);
    if (!active) printf("[entrada] mando por fichero: sí\n");
    active = true;
    if (n >= 4) {
        g_phys_sticks[0] = to_stick(v[0]), g_phys_sticks[1] = to_stick(v[1]);
        g_phys_sticks[2] = to_stick(v[2]), g_phys_sticks[3] = to_stick(v[3]);
    }
    g_auto_buttons = n == 5 ? buttons : 0;
    publish();
    return true;
}

void* walk(void*) {
    const std::string file = g_data + "/paseo";
    bool active = false;
    double t = 0;
    for (;;) {
        usleep(50'000);
        if (g_player_took_over) return nullptr;
        if (scripted_pad()) continue;
        const bool want = access(file.c_str(), F_OK) == 0;
        if (want != active) {
            active = want;
            printf("[entrada] paseo automático: %s\n", active ? "sí" : "no");
            if (!active) {
                for (auto& s : g_phys_sticks) s = 0;
                publish();
            }
        }
        if (!active) continue;
        t += 0.05;
        g_phys_sticks[0] = to_stick(0.6f * static_cast<float>(std::sin(t * 0.5)));
        g_phys_sticks[1] = to_stick(0.9f);                                          // adelante
        g_phys_sticks[2] = to_stick(0.35f * static_cast<float>(std::sin(t * 0.2)));  // la cámara barre
        publish();
    }
    return nullptr;
}

// --- Vibración ---
// nn::hid deja en g_input.rumble la amplitud que el juego quiere en el motor (0 parado, 1..255) y despierta a este
// hilo por g_input.rumble_serial. El vibrador de Android solo tiene API de Java, así que se llega por JNI con la
// actividad: Vibrator.vibrate(VibrationEffect.createOneShot(ms, amplitud)) y cancel(). Va en un hilo propio para que
// ningún hilo del juego quede enganchado a la máquina de Java (ART les mediría la pila y les pondría su guarda).
//
// En la Switch el valor se queda puesto hasta que el juego manda otro. Aquí cada orden es un pulso de 2 s que se
// renueva antes de acabar mientras el juego la mantenga: si el juego o este hilo se paran, el motor calla solo.
// Si algo de Java falla (no hay vibrador, falta el permiso VIBRATE del manifiesto), se anota una vez y no vibra.
constexpr jlong kPulseMs = 2000;
constexpr int64_t kRenewNs = 1'800'000'000;

void* vibrator(void* arg) {
    pthread_setname_np(pthread_self(), "Vibrador");
    auto* activity = static_cast<ANativeActivity*>(arg);
    JNIEnv* env = nullptr;
    JavaVMAttachArgs attach{JNI_VERSION_1_6, "Vibrador", nullptr};
    if (activity->vm->AttachCurrentThread(&env, &attach) != JNI_OK || !env) {
        printf("[vibra] no puedo entrar en la máquina de Java: sin vibración\n");
        return nullptr;
    }
    // Con una excepción pendiente la siguiente llamada JNI aborta el proceso: se mira y se limpia tras cada paso.
    bool broken = false;
    auto check = [&](const char* step) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            if (!broken) printf("[vibra] %s: excepción de Java, sin vibración\n", step);
            broken = true;
        }
        return !broken;
    };
    auto method = [&](jclass cls, const char* name, const char* signature) -> jmethodID {
        if (broken || !cls) return nullptr;
        jmethodID id = env->GetMethodID(cls, name, signature);
        return check(name) ? id : nullptr;
    };

    jobject service = nullptr;
    jclass effect_class = nullptr;
    jmethodID vibrate = nullptr, cancel = nullptr, one_shot = nullptr;
    bool present = false, amplitude_control = false;
    {
        jclass activity_class = env->GetObjectClass(activity->clazz);
        jmethodID get_service = method(activity_class, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
        jstring name = get_service ? env->NewStringUTF("vibrator") : nullptr;
        if (check("NewStringUTF") && name) service = env->CallObjectMethod(activity->clazz, get_service, name);
        if (!check("getSystemService")) service = nullptr;
        jclass service_class = service ? env->GetObjectClass(service) : nullptr;
        jmethodID has_vibrator = method(service_class, "hasVibrator", "()Z");
        jmethodID has_amplitude = method(service_class, "hasAmplitudeControl", "()Z");
        vibrate = method(service_class, "vibrate", "(Landroid/os/VibrationEffect;)V");
        cancel = method(service_class, "cancel", "()V");
        if (!broken && service_class) effect_class = env->FindClass("android/os/VibrationEffect");
        if (!check("VibrationEffect")) effect_class = nullptr;
        if (effect_class) {
            one_shot = env->GetStaticMethodID(effect_class, "createOneShot", "(JI)Landroid/os/VibrationEffect;");
            if (!check("createOneShot")) one_shot = nullptr;
        }
        if (has_vibrator && has_amplitude && vibrate && cancel && one_shot) {
            present = env->CallBooleanMethod(service, has_vibrator);
            if (!check("hasVibrator")) present = false;
            if (present) {
                amplitude_control = env->CallBooleanMethod(service, has_amplitude);
                if (!check("hasAmplitudeControl")) amplitude_control = false;
            }
            // cancel() ya pide el permiso: si falta, se sabe al arrancar y no en mitad del juego.
            if (present && !broken) {
                env->CallVoidMethod(service, cancel);
                check("cancel (¿falta el permiso VIBRATE en el manifiesto?)");
            }
        }
    }
    if (broken || !service || !one_shot || !present) {
        if (!broken)
            printf("[vibra] %s: sin vibración\n",
                   service && one_shot ? "la consola no tiene vibrador" : "no encuentro el vibrador de Android");
        activity->vm->DetachCurrentThread();
        return nullptr;
    }
    printf("[vibra] vibrador de Android listo (amplitud regulable: %s)\n", amplitude_control ? "sí" : "no, siempre al máximo");

    auto now_ns = [] {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
    };
    uint32_t applied = 0;
    int64_t started_ns = 0;
    int logged = 0;
    while (!broken) {
        // Primero el serial y luego el valor: si nn::hid lo cambia después, el futex ya no encuentra el serial leído
        // y vuelve enseguida.
        const uint32_t serial = g_input.rumble_serial.load();
        const uint32_t want = g_input.rumble.load();
        const int64_t now = now_ns();
        if (want != applied || (want != 0 && now - started_ns >= kRenewNs)) {
            if (want == 0) {
                env->CallVoidMethod(service, cancel);
                check("cancel");
            } else {
                const jint amplitude = static_cast<jint>(want > 255 ? 255 : want);
                jobject effect = env->CallStaticObjectMethod(effect_class, one_shot, kPulseMs, amplitude);
                if (check("createOneShot") && effect) {
                    env->CallVoidMethod(service, vibrate, effect);
                    check("vibrate");
                }
                if (effect) env->DeleteLocalRef(effect);
            }
            if (logged < 16 && want != applied) {
                logged++;
                printf("[vibra] motor a %u/255\n", want);
            }
            applied = want;
            started_ns = now;
        }
        timespec renew{};
        if (want != 0) {
            const int64_t left = kRenewNs - (now - started_ns);
            renew.tv_sec = static_cast<time_t>(left / 1'000'000'000);
            renew.tv_nsec = static_cast<long>(left % 1'000'000'000);
        }
        syscall(SYS_futex, reinterpret_cast<uint32_t*>(&g_input.rumble_serial), FUTEX_WAIT_PRIVATE, serial,
                want != 0 ? &renew : nullptr, nullptr, 0);
    }
    activity->vm->DetachCurrentThread();
    return nullptr;
}

// El último toque que se posó en el borde derecho de la pantalla (su hora de Android, en ns; 0 si no hay): la tecla BACK que
// llega poco después es el gesto de "atrás" del sistema hecho desde ese borde.
int64_t g_edge_touch_ns = 0;
int32_t g_edge_pointer_id = -1;  // el dedo que hizo ese toque (con varios dedos, solo él lo cancela)
constexpr int32_t kEdgePixels = 160;  // lo que Android cuenta como borde, con margen (hasta 48 dp)

int32_t on_input(android_app* app, AInputEvent* event) {
    take_over(event);
    const int32_t type = AInputEvent_getType(event);
    const int32_t source = AInputEvent_getSource(event);
    const int64_t event_ns = type == AINPUT_EVENT_TYPE_KEY ? AKeyEvent_getEventTime(event) : AMotionEvent_getEventTime(event);
    // Un evento de mando puede llegar antes de que toque sondear: así los controles desaparecen en cuanto se usa uno.
    if (AInputEvent_getDeviceId(event) > 0 && (source & (AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK)) &&
        event_ns - g_last_gamepad_check_ns >= 500'000'000) {
        g_last_gamepad_check_ns = event_ns;
        update_touch_controls(app);
    }
    if (type == AINPUT_EVENT_TYPE_KEY) {
        // El gesto de "atrás" del sistema desde el borde derecho (aparece una flecha): Android se queda con el toque y manda
        // la tecla BACK. No es el botón del juego (antes hacía de "-"): abre o cierra el panel del HUD (nvn/hud.cpp). Se
        // reconoce porque llega poco después de un toque que se posó en ese borde; el BACK de un botón físico o del borde
        // izquierdo sigue siendo "-".
        if (AKeyEvent_getKeyCode(event) == AKEYCODE_BACK &&
            !(source & (AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK))) {
            // Android se queda con el gesto del borde derecho y a veces no nos da su ACTION_DOWN: por eso cualquier
            // BACK que no venga de un mando abre o cierra el panel. El BACK del mando sigue siendo el botón "-".
            if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN) toggle_hud_panel();
            return 1;  // DOWN y UP: ni "-" ni cerrar la app
        }
        // La lectura (por posición o por nombre) solo cuenta para A/B/X/Y: las demás teclas (volumen, atrás, las de otros
        // dispositivos) no preguntan por ella, y así no sueltan los botones de un mando al cambiar la de otro.
        const int32_t keycode = AKeyEvent_getKeyCode(event);
        const bool face = keycode == AKEYCODE_BUTTON_A || keycode == AKEYCODE_BUTTON_B || keycode == AKEYCODE_BUTTON_X ||
                          keycode == AKEYCODE_BUTTON_Y;
        uint64_t bit = button_for(keycode, face && xbox_layout(app->activity, AInputEvent_getDeviceId(event)));
        static int logged = 0;  // DEPURACIÓN: las primeras teclas que llegan (de qué dispositivo)
        if (logged++ < 12)
            printf("[entrada] tecla %d acción %d dispositivo %d fuente %#x -> %#llx (en %p)\n", AKeyEvent_getKeyCode(event),
                   AKeyEvent_getAction(event), AInputEvent_getDeviceId(event), AInputEvent_getSource(event),
                   static_cast<unsigned long long>(bit), static_cast<void*>(&g_input));
        if (!bit) return 0;
        if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN) {
            g_key_buttons |= bit;
            timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            g_input.latched |= bit;
            g_input.latched_until_ns = int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec + 60'000'000;  // ~4 frames
        }
        else if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_UP)
            g_key_buttons &= ~bit;
        publish();
        return 1;  // si no, Android convierte B en "atrás" y cierra la app
    }
    // Pantalla táctil, igual que nx2androidX: los dedos que caen en un control mueven botones/sticks; el gesto del
    // borde derecho abre el panel del HUD; cualquier otro dedo se publica como toque de la pantalla táctil del juego
    // (nn::hid::GetTouchScreenState). Con el panel abierto, todos los dedos van al HUD.
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
        (AInputEvent_getSource(event) & AINPUT_SOURCE_TOUCHSCREEN) == AINPUT_SOURCE_TOUCHSCREEN) {
        const int32_t action = AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK;
        // El NDK no tiene AMotionEvent_getActionIndex(): el índice viene en los bits altos de getAction().
        const int32_t index = action == AMOTION_EVENT_ACTION_MOVE
                                  ? 0
                                  : ((AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                                     AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);
        const bool panel = g_input.hud_panel_open.load(std::memory_order_acquire) != 0;
        const bool editing = g_input.touch_layout_edit.load(std::memory_order_acquire) != 0;
        if (!editing && (g_layout_editor.pointer >= 0 || g_layout_editor.second >= 0)) finish_layout_editor();
        if (panel && virtual_active()) clear_virtual(true);

        if (action == AMOTION_EVENT_ACTION_DOWN || action == AMOTION_EVENT_ACTION_POINTER_DOWN) {
            const int32_t id = AMotionEvent_getPointerId(event, index);
            float x = 0, y = 0;
            view_xy(app, AMotionEvent_getX(event, index), AMotionEvent_getY(event, index), x, y);
            const bool edge = x >= window_w(app) - static_cast<float>(kEdgePixels);
            // El borde derecho sigue siendo del panel incluso editando: así se puede volver a abrir para salir.
            if (edge && !hud_pointer()) {
                hud_down(id, x, y);
                g_edge_touch_ns = AMotionEvent_getEventTime(event);
                g_edge_pointer_id = id;
                return 1;
            }
            if (editing && !panel) {
                layout_edit_down(app, id, x, y);
                return 1;
            }
            if (!panel && g_touch_shown.load(std::memory_order_relaxed)) {
                const int control = nnsdk::touch::hit(touch_layout(app), x, y);
                if (control == nnsdk::touch::kMenu) {
                    toggle_hud_panel();
                    return 1;
                }
                if (control >= 0) {
                    if (TouchPointer* p = free_pointer()) {
                        p->id = id;
                        p->control = control;
                        if (control == nnsdk::touch::kLeftStick || control == nnsdk::touch::kRightStick)
                            update_stick(app, control, x, y);
                        else
                            press_control(control);
                    }
                    return 1;
                }
            }
            if (!panel) {
                game_touch_down(app, id, x, y);  // dedo para el juego, no para los controles ni el HUD
            } else if (!hud_pointer()) {
                hud_down(id, x, y);
            }
            return 1;
        }

        if (action == AMOTION_EVENT_ACTION_MOVE) {
            const int32_t count = AMotionEvent_getPointerCount(event);
            for (int32_t i = 0; i < count; i++) {
                const int32_t id = AMotionEvent_getPointerId(event, i);
                TouchPointer* p = find_pointer(id);
                float x = 0, y = 0;
                view_xy(app, AMotionEvent_getX(event, i), AMotionEvent_getY(event, i), x, y);
                if (editing && !panel) {
                    layout_edit_move(app, id, x, y);
                    continue;
                }
                if (!p) continue;
                if (p->control == kGameTouchOwner)
                    game_touch_move(app, p->slot, x, y);
                else if (p->control == nnsdk::touch::kLeftStick || p->control == nnsdk::touch::kRightStick)
                    update_stick(app, p->control, x, y);
                else if (p->control == kHudOwner)
                    hud_move(x, y);
            }
            return 1;
        }

        if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_POINTER_UP) {
            const int32_t id = AMotionEvent_getPointerId(event, index);
            float x = 0, y = 0;
            view_xy(app, AMotionEvent_getX(event, index), AMotionEvent_getY(event, index), x, y);
            if (TouchPointer* p = find_pointer(id)) {
                if (p->control == kGameTouchOwner) {
                    game_touch_up(app, p->slot, x, y);
                } else if (p->control == nnsdk::touch::kLeftStick || p->control == nnsdk::touch::kRightStick) {
                    const int axis = p->control == nnsdk::touch::kLeftStick ? 0 : 2;
                    const int32_t ox = g_touch_sticks[axis].exchange(0, std::memory_order_relaxed);
                    const int32_t oy = g_touch_sticks[axis + 1].exchange(0, std::memory_order_relaxed);
                    if (ox != 0 || oy != 0) touch_changed();
                } else if (p->control == kHudOwner) {
                    hud_end(x, y, 0);
                } else if (p->control >= 0) {
                    release_control(p->control);
                }
                *p = {};
            }
            if (editing) layout_edit_up(id);
            if (id == g_edge_pointer_id) {
                g_edge_touch_ns = 0;
                g_edge_pointer_id = -1;
            }
            return 1;
        }

        if (action == AMOTION_EVENT_ACTION_CANCEL) {
            if (editing) finish_layout_editor();
            if (TouchPointer* p = hud_pointer()) {
                float x = 0, y = 0;
                view_xy(app, AMotionEvent_getX(event, 0), AMotionEvent_getY(event, 0), x, y);
                hud_end(x, y, 2);
            }
            clear_virtual(true);
            for (auto& p : g_touch_pointers) p = {};
            g_edge_touch_ns = 0;
            g_edge_pointer_id = -1;
            return 1;
        }
        return 1;
    }
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
        (AInputEvent_getSource(event) & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK) {
        auto axis = [&](int32_t a) { return AMotionEvent_getAxisValue(event, a, 0); };
        float lx = axis(AMOTION_EVENT_AXIS_X), ly = axis(AMOTION_EVENT_AXIS_Y);
        float rx = axis(AMOTION_EVENT_AXIS_Z), ry = axis(AMOTION_EVENT_AXIS_RZ);
        g_phys_sticks[0] = to_stick(lx);
        g_phys_sticks[1] = to_stick(-ly);  // en Android abajo es positivo
        g_phys_sticks[2] = to_stick(rx);
        g_phys_sticks[3] = to_stick(-ry);
        float hx = axis(AMOTION_EVENT_AXIS_HAT_X), hy = axis(AMOTION_EVENT_AXIS_HAT_Y);
        float lt = std::fmax(axis(AMOTION_EVENT_AXIS_LTRIGGER), axis(AMOTION_EVENT_AXIS_BRAKE));
        float rt = std::fmax(axis(AMOTION_EVENT_AXIS_RTRIGGER), axis(AMOTION_EVENT_AXIS_GAS));
        uint64_t b = 0;
        if (hx < -0.5f) b |= kLeft;
        if (hx > 0.5f) b |= kRight;
        if (hy < -0.5f) b |= kUp;
        if (hy > 0.5f) b |= kDown;
        if (lt > 0.5f) b |= kZL;
        if (rt > 0.5f) b |= kZR;
        if (lx < -0.5f) b |= kStickLLeft;
        if (lx > 0.5f) b |= kStickLRight;
        if (ly < -0.5f) b |= kStickLUp;
        if (ly > 0.5f) b |= kStickLDown;
        if (rx < -0.5f) b |= kStickRLeft;
        if (rx > 0.5f) b |= kStickRRight;
        if (ry < -0.5f) b |= kStickRUp;
        if (ry > 0.5f) b |= kStickRDown;
        g_axis_buttons = b;
        publish();
        return 1;
    }
    return 0;
}

void* game_main(void*) {
    int code = nier_run(g_cfg);
    __android_log_print(ANDROID_LOG_INFO, "NieR", "nier_run terminó: %d", code);
    return nullptr;
}

NnsdkWindow g_window_state;

void on_cmd(android_app* app, int32_t cmd) {
    if (cmd == APP_CMD_INIT_WINDOW && app->window) {
        g_window_state.window = app->window;
        if (!g_cfg.native_window) {  // la primera: arranca el juego
            g_cfg.native_window = app->window;
            g_window_state.serial = g_window_state.done = 1;
            pthread_t thread;
            pthread_create(&thread, nullptr, game_main, nullptr);
            pthread_detach(thread);
        } else {
            g_window_state.serial++;  // al volver de segundo plano: el presentador crea el swapchain en la nueva
        }
    } else if (cmd == APP_CMD_TERM_WINDOW && g_cfg.native_window) {
        // Android destruye la ventana en cuanto volvemos de aquí: el presentador tiene que soltarla antes (como mucho
        // 1,5 s, para no bloquear la app; presenta cada 33 ms).
        g_window_state.window = nullptr;
        const uint32_t serial = ++g_window_state.serial;
        for (int k = 0; k < 150 && g_window_state.done.load() != serial; k++) usleep(10'000);
    }
}

// Atiende a Android hasta que cierra la actividad.
[[noreturn]] void pump(android_app* app) {
    while (!app->destroyRequested) {
        android_poll_source* source = nullptr;
        hid_touch_flush();  // limpia los End que ya vio el juego
        static uint32_t layout_reset_seen = 0;
        if (const uint32_t r = g_input.touch_layout_reset.load(std::memory_order_acquire); r != layout_reset_seen) {
            layout_reset_seen = r;
            reset_touch_layout_now();
        }
        static uint32_t edit_seen = 0;
        if (const uint32_t edit = g_input.touch_layout_edit.load(std::memory_order_acquire); edit != edit_seen) {
            if (!edit) finish_layout_editor();  // el panel puede cerrar el editor sin pasar por el botón EXIT
            clear_layout_selection();          // sesión nueva: ningún control queda marcado como elegido
            edit_seen = edit;
        }
        if (const int32_t steps = g_input.touch_size_delta.exchange(0, std::memory_order_acq_rel); steps != 0)
            apply_touch_size(steps);
        if (const int32_t steps = g_input.touch_alpha_delta.exchange(0, std::memory_order_acq_rel); steps != 0)
            apply_touch_alpha(steps);
        // 500 ms, no -1: además de los eventos de Android hay que mirar de vez en cuando si llegó o se fue un mando.
        if (ALooper_pollOnce(500, nullptr, nullptr, reinterpret_cast<void**>(&source)) >= 0 && source)
            source->process(app, source);
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const int64_t now = int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
        if (now - g_last_gamepad_check_ns >= 1'000'000'000) {
            g_last_gamepad_check_ns = now;
            update_touch_controls(app);
        }
    }
    exit(0);
}

}  // namespace

// Pantalla completa de verdad: el tema Fullscreen solo quita la barra de estado. Con la navegación de tres botones (o la
// barra de gestos visible) la de abajo se quedaba encima del juego (lo reportó un jugador con una Retroid Pocket 5).
// Modo inmersivo "sticky": barras ocultas y el contenido por debajo de ellas; deslizando desde el borde salen un momento
// y se vuelven a esconder. Tiene que pedirse en el hilo de la interfaz, así que va en el aviso de foco de la actividad
// (que el pegamento de NDK recibe en ese hilo), envuelto: cada vez que la ventana gana el foco (al abrir y al volver de
// otra app). <datos>/con_barras_sistema (al ganar el foco): como antes.
void (*g_glue_focus)(ANativeActivity*, int) = nullptr;
void hide_system_bars(ANativeActivity* activity) {
    if (!g_data.empty() && access((g_data + "/con_barras_sistema").c_str(), F_OK) == 0) return;
    JNIEnv* env = activity->env;
    if (!env) return;
    // View.SYSTEM_UI_FLAG_*: LAYOUT_STABLE 0x100, LAYOUT_HIDE_NAVIGATION 0x200, LAYOUT_FULLSCREEN 0x400,
    // HIDE_NAVIGATION 0x2, FULLSCREEN 0x4, IMMERSIVE_STICKY 0x1000.
    constexpr jint kFlags = 0x100 | 0x200 | 0x400 | 0x2 | 0x4 | 0x1000;
    jclass activity_class = env->GetObjectClass(activity->clazz);
    jmethodID get_window = activity_class ? env->GetMethodID(activity_class, "getWindow", "()Landroid/view/Window;") : nullptr;
    jobject window = get_window ? env->CallObjectMethod(activity->clazz, get_window) : nullptr;
    jclass window_class = window ? env->GetObjectClass(window) : nullptr;
    jmethodID get_decor = window_class ? env->GetMethodID(window_class, "getDecorView", "()Landroid/view/View;") : nullptr;
    jobject decor = get_decor ? env->CallObjectMethod(window, get_decor) : nullptr;
    jclass view_class = decor ? env->GetObjectClass(decor) : nullptr;
    jmethodID set_ui = view_class ? env->GetMethodID(view_class, "setSystemUiVisibility", "(I)V") : nullptr;
    if (set_ui) env->CallVoidMethod(decor, set_ui, kFlags);
    const bool failed = env->ExceptionCheck();
    if (failed) env->ExceptionClear();
    static bool logged = false;
    if (!logged || failed) printf("[pantalla] barras del sistema ocultas (modo inmersivo): %s\n", set_ui && !failed ? "sí" : "no se pudo");
    logged = true;
    for (jobject o : {static_cast<jobject>(activity_class), window, static_cast<jobject>(window_class), decor,
                      static_cast<jobject>(view_class)})
        if (o) env->DeleteLocalRef(o);
}
void on_window_focus(ANativeActivity* activity, int focused) {
    if (focused) hide_system_bars(activity);
    if (g_glue_focus) g_glue_focus(activity, focused);
}

void android_main(android_app* app) {
    // Lo primero: el hilo principal sigue con onCreate/onResume mientras tanto y el foco llega mucho después.
    if (!g_glue_focus) {
        g_glue_focus = app->activity->callbacks->onWindowFocusChanged;
        app->activity->callbacks->onWindowFocusChanged = on_window_focus;
    }
    if (FILE* f = fopen((std::string(app->activity->internalDataPath) + "/carpeta.txt").c_str(), "r")) {
        char line[4096] = {};
        if (fgets(line, sizeof line, f)) g_data.assign(line, strcspn(line, "\r\n"));
        fclose(f);
    }
    if (g_data.empty()) {
        __android_log_print(ANDROID_LOG_ERROR, "NieR", "sin carpeta del juego: abre la app desde su icono");
        ANativeActivity_finish(app->activity);
        pump(app);
    }
    setenv("NIER_DATA", g_data.c_str(), 1);
    // Para el teclado de nnsdk (teclado_android.cpp): la VM y la actividad, que es una referencia global mientras vive.
    char puntero[32];
    snprintf(puntero, sizeof puntero, "%p", static_cast<void*>(app->activity->vm));
    setenv("NIER_JAVA_VM", puntero, 1);
    snprintf(puntero, sizeof puntero, "%p", static_cast<void*>(app->activity->clazz));
    setenv("NIER_ACTIVIDAD", puntero, 1);
    setenv("NIER_SETUP", "1", 1);  // la carpeta sale de la pantalla de inicio: el panel del HUD ofrece cambiarla
    setenv("NIER_TV_MODE", "1", 1);  // este port tiene modo TV (nnsdk::tv_mode): el panel del HUD lo ofrece
    setenv("NIER_TRAZA_DESDE", "94", 1);  // DEPURACIÓN: también vuelca los shaders de los draws trazados desde aquí
    setenv("NIER_VOLCAR_TRAS", "", 1);  // DEPURACIÓN: RT tras esos draws
    setenv("NIER_VOLCAR_TAM", "", 1);  // DEPURACIÓN: RT tras los draws a ese tamaño
    setenv("NIER_AUTOJUEGO", "", 1);  // DEPURACIÓN: "150": disparo y zigzag automáticos desde el segundo 150
    setenv("NIER_TEX_SUST", "", 1);  // DEPURACIÓN
    setenv("NIER_VOLCAR_TEX", "", 1);  // DEPURACIÓN
    setenv("NIER_TRAZA_LIGERA", "1", 1);
    setenv("NIER_SONDA_MEMORIA", "", 1);  // DEPURACIÓN: "1": mide los límites del driver al arrancar  // DEPURACIÓN: trazas sin volcar render targets ni shaders
    std::string log = g_data + "/log.txt";
    if (freopen(log.c_str(), "w", stdout)) {
        // Por bloques: línea a línea, cada printf era una escritura en la SD. <datos>/registro o <datos>/log_lineas: línea
        // a línea (para leerlo en vivo, y lo último no se pierde si el proceso se cae).
        static char buffer[1 << 16];
        const bool verbose = access((g_data + "/registro").c_str(), F_OK) == 0 ||
                             access((g_data + "/log_lineas").c_str(), F_OK) == 0;
        setvbuf(stdout, verbose ? nullptr : buffer, verbose ? _IOLBF : _IOFBF, verbose ? 0 : sizeof buffer);
        const bool direct = access((g_data + "/log_directo").c_str(), F_OK) == 0;
        const bool piped = !direct && start_log_pipe();
        dup2(fileno(stdout), STDERR_FILENO);
        __android_log_print(ANDROID_LOG_INFO, "NieR", "log en %s (%s)", log.c_str(), piped ? "por tubería" : "directo");
    } else {
        __android_log_print(ANDROID_LOG_ERROR, "NieR", "no puedo escribir %s: ¿falta el permiso de archivos?",
                            log.c_str());
    }
    // Perfil del POCO X3 Pro (6/128): mismo grupo de núcleos que el Snapdragon 865, pero Adreno 640 y algo menos de
    // memoria. El presentador usa NIER_LOW_END para bajar la resolución antes y que el FSR completo se desactive antes.
    {
        char model[PROP_VALUE_MAX] = "", device[PROP_VALUE_MAX] = "";
        __system_property_get("ro.product.model", model);
        __system_property_get("ro.product.device", device);
        const bool poco = strcasestr(model, "M2102J20") || strcasestr(model, "2102J20") ||
                          strcasestr(model, "POCO X3 PRO") || strcasestr(device, "vayu") || strcasestr(device, "bhima");
        if (poco) {
            setenv("NIER_DEVICE_PROFILE", "poco_x3_pro", 1);
            setenv("NIER_LOW_END", "1", 1);
            printf("[perfil] POCO X3 Pro: modo de baja gama (resolución y FSR conservadores)\n");
        }
    }
    g_touch_enabled = access((g_data + "/sin_touch").c_str(), F_OK) != 0;
    printf("[entrada] sin_touch: %s\n", g_touch_enabled ? "no" : "sí");
    const std::string layout_file = nnsdk::touch::layout_config_path();
    if (nnsdk::touch::load_layout_config(layout_file.c_str(), g_touch_layout_cfg))
        printf("[entrada] disposición táctil cargada: %s\n", layout_file.c_str());
    publish_touch_layout();
    fflush(stdout);
    update_touch_controls(app);

    g_cfg.exefs = rutas::get().exefs;
    g_cfg.nnsdk = "libnnsdk.so";
    // DEPURACIÓN: el vigilante interrumpe el hilo del juego cada 15 s para volcar su pila (un tirón y más de 100 líneas en
    // la SD cada vez): solo con <datos>/registro.
    g_cfg.watchdog_seconds = access((g_data + "/registro").c_str(), F_OK) == 0 ? 15 : 0;
    g_cfg.input = &g_input;
    g_cfg.window_state = &g_window_state;
    if (const char* a = getenv("NIER_AUTOJUEGO"); a && *a) {
        pthread_t thread;
        pthread_create(&thread, nullptr, autoplay, nullptr);
        pthread_detach(thread);
    }
    g_recording = access((g_data + "/grabar").c_str(), F_OK) == 0;
    g_replaying = access((g_data + "/reproducir").c_str(), F_OK) == 0;
    if (g_recording && !g_replaying) {
        pthread_t thread;
        pthread_create(&thread, nullptr, recorder, nullptr);
        pthread_detach(thread);
        printf("[entrada] grabando el mando en <datos>/grabacion.txt\n");
    }
    if (g_replaying) {
        pthread_t thread;
        pthread_create(&thread, nullptr, replayer, nullptr);
        pthread_detach(thread);
    }
    {
        pthread_t thread;
        pthread_create(&thread, nullptr, walk, nullptr);
        pthread_detach(thread);
    }
    // <datos>/sin_vibracion al abrir el juego: el hilo del vibrador ni se crea (nn::hid mira el mismo fichero en vivo
    // para dejar de pedir vibración).
    if (access((g_data + "/sin_vibracion").c_str(), F_OK) == 0) {
        printf("[vibra] <datos>/sin_vibracion: sin vibración\n");
    } else {
        pthread_t thread;
        pthread_create(&thread, nullptr, vibrator, app->activity);
        pthread_detach(thread);
    }

    // Como cualquier juego: la pantalla no se apaga mientras corre.
    ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON, 0);
    app->onAppCmd = on_cmd;
    app->onInputEvent = on_input;
    pump(app);
}
