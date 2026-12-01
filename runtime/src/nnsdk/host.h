#pragma once
// Lo que el loader le pasa a libnnsdk.so antes de arrancar el juego.

#include <stddef.h>
#include <stdint.h>

#include <atomic>

// Mando de la Flip, ya en términos de la Switch: lo escribe el loader con los eventos de Android y lo
// lee nn::hid (modo portátil).
struct NnsdkInput {
    std::atomic<uint64_t> buttons{0};  // bits de nn::hid::NpadButton (A 0, B 1, X 2, Y 3 …)
    std::atomic<int32_t> sticks[4] = {};  // izquierdo x, y; derecho x, y; -32767..32767, y positivo arriba
    // Pulsaciones recientes: siguen contando hasta latched_until_ns (CLOCK_MONOTONIC) aunque ya se hayan
    // soltado, para que un toque más corto que un frame no se pierda entre dos lecturas del juego.
    std::atomic<uint64_t> latched{0};
    std::atomic<int64_t> latched_until_ns{0};
    // La pantalla táctil, para el panel del HUD (nvn/hud.cpp): el último toque de un dedo. Dónde se posó y por dónde va
    // (o dónde se levantó), en píxeles de la ventana: x en los 32 bits bajos, y en los altos. touch_state: 1 posado,
    // 0 levantado, 2 cancelado. touch_serial sube al posarse cada toque nuevo, después de escribir lo demás.
    std::atomic<uint64_t> touch_start{0}, touch_last{0};
    std::atomic<uint32_t> touch_state{0}, touch_serial{0};
    // El gesto de "atrás" del sistema desde el borde derecho de la pantalla (Android se queda con el toque y a la app le
    // llega la tecla BACK): abre o cierra el panel del HUD. En los 32 bits altos, el touch_serial del toque que lo hizo; en
    // los bajos, una cuenta que sube con cada gesto.
    std::atomic<uint64_t> hud_gesture{0};
    // The device's motion sensor (android/java Motion.java, through the loader): the latest samples, sample i in
    // motion[i % kMotionSamples]; motion_count counts every sample written and goes up after it is. In the screen's axes
    // (x to the right, y up, z out of the screen): the gyroscope in rad/s, the acceleration in m/s² (+9.8 up at rest),
    // the time in ns (the sensor's clock). Read by nn::hid's six-axis sensor (hid.cpp).
    static constexpr int kMotionSamples = 64;
    struct MotionSample {
        float gyro[3], accel[3];
        int64_t time_ns;
    } motion[kMotionSamples] = {};
    std::atomic<uint64_t> motion_count{0};
    // The game's vibration for player 1 (nn::hid's vibration targets, hid_vibration.cpp), one sample per 5 ms Update,
    // the game's own strength (all 0 while Gameplay > Vibration is off): sample i in rumble[i % kRumbleSamples],
    // rumble_count counts every sample written and goes up after it is. Each sample: bits 0-7 everything together (for
    // a single motor), 8-15 the left actuator (a controller's left motor), 16-23 the right one (its right motor),
    // 0..255 for 0..1. The app reads the new ones every 20 ms (GameActivity, nativeRumbleRead), scales them by the
    // setting's strength and plays them.
    static constexpr int kRumbleSamples = 512;
    std::atomic<uint32_t> rumble[kRumbleSamples] = {};
    std::atomic<uint64_t> rumble_count{0};
};

// La ventana de Android: se destruye al irse la app a segundo plano (o al apagar la pantalla) y llega otra al volver.
// La escribe el loader (APP_CMD_TERM_WINDOW / INIT_WINDOW, serial + 1 en cada cambio); el presentador (window.cpp)
// deja de usar la vieja, crea la superficie y el swapchain en la nueva y apunta en done el serial que ya atendió.
struct NnsdkWindow {
    std::atomic<void*> window{nullptr};
    std::atomic<uint32_t> serial{0}, done{0};
};

// El teclado de la consola (nn::swkbd): nnsdk rellena la petición, le da un serial nuevo y llama a ask_text; la app lo
// pregunta con un cuadro de Android (GameActivity.askText) y el loader deja la respuesta y después pone answered al
// serial de la petición. Una a la vez: la respuesta a un serial que ya no es el último se tira. Todo en UTF-16, como
// el SDK (y Java).
struct NnsdkText {
    uint32_t serial = 0;
    char16_t header[65] = {}, guide[257] = {}, initial[501] = {}, error[513] = {};
    int32_t min_length = 0, max_length = 0;  // en caracteres; 0: sin límite
    bool password = false, multiline = false;
    std::atomic<uint32_t> answered{0};
    int32_t result = 0;  // 1 aceptado, 0 cancelado, -1 no hay cuadro (la actividad no lo tiene): se sigue sin él
    char16_t text[501] = {};
    int32_t length = 0;
};

struct NnsdkHost {
    // El juego exporta su propio allocator: lo que libnnsdk le devuelva y él libere va por aquí.
    void* (*game_malloc)(size_t);
    void (*game_free)(void*);
    void* (*game_new)(size_t);    // operator new del juego (_Znwm)
    void (*game_delete)(void*);   // operator delete del juego (_ZdlPv)
    // Se llama al principio de cada hilo que crea nn::os.
    void (*thread_start)();
    // La plantilla del TLS del juego (thread_local), de __nnmusl_init_dso: ver loader/tls.h.
    void (*tls_template)(const void* image, size_t image_size, size_t total_size, size_t align);
    // Stub con nombre que registra sus llamadas y devuelve ret (funciones NVN sin implementar).
    void* (*make_stub)(const char* name, uint64_t ret);
    // ANativeWindow* de la APK; nullptr si se corre desde la terminal.
    void* native_window;
    // Estado del mando (nullptr en la terminal: no hay mando conectado).
    NnsdkInput* input;
    // La ventana actual (nullptr en la terminal: la de native_window no cambia).
    NnsdkWindow* window_state;
    // DEPURACIÓN: el próximo acceso a la página de addr se registra (pc, lr, backtrace) y se deja pasar.
    void (*watch_writes)(uint64_t addr);
    // Dónde quedó main (base y tamaño): para leer y tocar datos del juego por su offset (ver window.cpp, MaxFps).
    const uint8_t* main_base;
    size_t main_size;
    // For the cheats (cheats.cpp): main's code segment (what's executable, from main_base) and its build ID, the first
    // 32 bytes of the NSO header's module ID (cheat files are named after the first 8, in hex)
    size_t main_text_size;
    uint8_t main_build_id[32];
    // El teclado (NnsdkText); nullptr en la terminal: nombre.txt o "Flip", como antes.
    NnsdkText* text_input;
    void (*ask_text)(NnsdkText*);
};

extern "C" void nnsdk_attach(const NnsdkHost* host);
