#version 450
// Triángulo que cubre toda la pantalla; el scissor limita el pase a la caja de cada control.
// La Y del framebuffer va hacia abajo y la del clip hacia arriba: se voltea aquí para que la fila 0 del buffer (la que
// dibuja la CPU arriba) acabe arriba en la pantalla.
layout(location = 0) out vec2 v_uv;

void main() {
    const vec2 p = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
    v_uv = vec2(p.x, 1.0 - p.y);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
