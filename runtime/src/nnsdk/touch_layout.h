#pragma once
// Disposición de los controles táctiles, compartida por el loader (que los pulsa) y por el presentador (que los dibuja).
// Las coordenadas son píxeles de la ventana/swapchain, con el origen arriba a la izquierda.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nnsdk::touch {

enum Control : int {
    kNone = -1,
    kLeftStick = 0,
    kRightStick,
    kFaceA,
    kFaceB,
    kFaceX,
    kFaceY,
    kShoulderL,
    kShoulderZL,
    kShoulderR,
    kShoulderZR,
    kMinus,
    kPlus,
    kDpadUp,
    kDpadDown,
    kDpadLeft,
    kDpadRight,
    kCount
};

struct Circle {
    float x = 0, y = 0, r = 0;
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
};

struct Layout {
    float w = 0, h = 0;
    Circle left_stick{}, right_stick{};
    Circle face[4]{};  // A (derecha), B (abajo), X (arriba), Y (izquierda)
    Circle dpad[4]{};  // arriba, abajo, izquierda, derecha
    Rect l{}, zl{}, r{}, zr{}, minus{}, plus{};
};

inline Layout make_layout(float w, float h) {
    Layout l;
    l.w = w;
    l.h = h;
    const float stick_r = std::max(38.0f, h * 0.095f);
    l.left_stick = {w * 0.145f, h * 0.72f, stick_r};
    l.right_stick = {w * 0.655f, h * 0.72f, std::max(34.0f, h * 0.085f)};

    // El gesto de "atrás" del sistema vive en los 160 px del borde derecho. Ningún control debe taparlo: ni los
    // hombros ni el grupo de botones (A queda a la derecha del centro del grupo).
    const float edge = 170.0f;

    const float face_r = std::max(24.0f, h * 0.045f);
    const float gap = h * 0.085f;
    const float fx = std::min(w * 0.865f, w - edge - gap - face_r * 1.18f - 8.0f);
    const float fy = h * 0.70f;
    l.face[0] = {fx + gap, fy, face_r};  // A
    l.face[1] = {fx, fy + gap, face_r};  // B
    l.face[2] = {fx, fy - gap, face_r};  // X
    l.face[3] = {fx - gap, fy, face_r};  // Y

    // Cruceta abajo a la izquierda, separada del stick: en pantallas 20:9 queda sitio y no estorba al gesto de atrás.
    const float dr = std::clamp(h * 0.032f, 22.0f, 44.0f);
    const float dg = dr * 1.55f;
    const float dx = std::max(dr + 12.0f, w * 0.075f), dy = h - dg - dr - std::max(8.0f, h * 0.018f);
    l.dpad[0] = {dx, dy - dg, dr};
    l.dpad[1] = {dx, dy + dg, dr};
    l.dpad[2] = {dx - dg, dy, dr};
    l.dpad[3] = {dx + dg, dy, dr};

    const float bw = std::max(96.0f, w * 0.085f);
    const float bh = std::max(44.0f, h * 0.075f);
    const float margin = std::max(24.0f, w * 0.035f);
    l.l = {margin, h * 0.10f, bw, bh};
    l.zl = {margin, h * 0.19f, bw, bh};
    l.r = {w - margin - bw, h * 0.10f, bw, bh};
    l.zr = {w - margin - bw, h * 0.19f, bw, bh};
    if (l.r.x + l.r.w > w - edge) {
        l.r.x = std::max(margin, w - edge - l.r.w);
        l.zr.x = l.r.x;
    }

    const float sw = std::max(48.0f, w * 0.045f);
    const float sh = std::max(36.0f, h * 0.055f);
    l.minus = {w * 0.465f - sw * 0.5f, h * 0.07f, sw, sh};
    l.plus = {w * 0.535f - sw * 0.5f, h * 0.07f, sw, sh};
    return l;
}

inline bool in_circle(const Circle& c, float x, float y, float factor) {
    const float dx = x - c.x, dy = y - c.y;
    const float r = c.r * factor;
    return dx * dx + dy * dy <= r * r;
}

inline bool in_rect(const Rect& r, float x, float y, float pad = 0.0f) {
    return x >= r.x - pad && x <= r.x + r.w + pad && y >= r.y - pad && y <= r.y + r.h + pad;
}

// Devuelve el control que empieza en (x, y), o kNone. Los botones tienen prioridad sobre los sticks para que el borde
// de un stick no se coma un botón cercano.
inline int hit(const Layout& l, float x, float y) {
    if (in_rect(l.l, x, y, 8)) return kShoulderL;
    if (in_rect(l.zl, x, y, 8)) return kShoulderZL;
    if (in_rect(l.r, x, y, 8)) return kShoulderR;
    if (in_rect(l.zr, x, y, 8)) return kShoulderZR;
    if (in_rect(l.minus, x, y, 8)) return kMinus;
    if (in_rect(l.plus, x, y, 8)) return kPlus;
    for (int i = 0; i < 4; i++)
        if (in_circle(l.face[i], x, y, 1.18f)) return kFaceA + i;
    for (int i = 0; i < 4; i++)
        if (in_circle(l.dpad[i], x, y, 1.18f)) return kDpadUp + i;
    if (in_circle(l.left_stick, x, y, 1.35f)) return kLeftStick;
    if (in_circle(l.right_stick, x, y, 1.45f)) return kRightStick;
    return kNone;
}

// Bit de nn::hid::NpadButton que pulsa cada botón táctil (los sticks no pulsan un bit fijo).
inline uint64_t npad_bit(int control) {
    switch (control) {
        case kFaceA: return 1ull << 0;
        case kFaceB: return 1ull << 1;
        case kFaceX: return 1ull << 2;
        case kFaceY: return 1ull << 3;
        case kShoulderL: return 1ull << 6;
        case kShoulderR: return 1ull << 7;
        case kShoulderZL: return 1ull << 8;
        case kShoulderZR: return 1ull << 9;
        case kPlus: return 1ull << 10;
        case kMinus: return 1ull << 11;
        case kDpadUp: return 1ull << 13;
        case kDpadDown: return 1ull << 15;
        case kDpadLeft: return 1ull << 12;
        case kDpadRight: return 1ull << 14;
        default: return 0;
    }
}

// Caja que cubre un control, para limitar el scissor del pase Vulkan. Incluye el borde y los dedos del stick.
inline Rect bounds(const Layout& l, int control, float margin = 4.0f) {
    switch (control) {
        case kLeftStick: {
            const Circle& c = l.left_stick;
            const float r = c.r * 1.35f + margin;
            return {c.x - r, c.y - r, r * 2, r * 2};
        }
        case kRightStick: {
            const Circle& c = l.right_stick;
            const float r = c.r * 1.45f + margin;
            return {c.x - r, c.y - r, r * 2, r * 2};
        }
        case kFaceA:
        case kFaceB:
        case kFaceX:
        case kFaceY: {
            const Circle& c = l.face[control - kFaceA];
            const float r = c.r * 1.18f + margin;
            return {c.x - r, c.y - r, r * 2, r * 2};
        }
        case kShoulderL: return {l.l.x - margin, l.l.y - margin, l.l.w + margin * 2, l.l.h + margin * 2};
        case kShoulderZL: return {l.zl.x - margin, l.zl.y - margin, l.zl.w + margin * 2, l.zl.h + margin * 2};
        case kShoulderR: return {l.r.x - margin, l.r.y - margin, l.r.w + margin * 2, l.r.h + margin * 2};
        case kShoulderZR: return {l.zr.x - margin, l.zr.y - margin, l.zr.w + margin * 2, l.zr.h + margin * 2};
        case kMinus: return {l.minus.x - margin, l.minus.y - margin, l.minus.w + margin * 2, l.minus.h + margin * 2};
        case kPlus: return {l.plus.x - margin, l.plus.y - margin, l.plus.w + margin * 2, l.plus.h + margin * 2};
        case kDpadUp:
        case kDpadDown:
        case kDpadLeft:
        case kDpadRight: {
            const Circle& c = l.dpad[control - kDpadUp];
            const float r = c.r * 1.18f + margin;
            return {c.x - r, c.y - r, r * 2, r * 2};
        }
        default: return {};
    }
}

}  // namespace nnsdk::touch
