#version 450
// Triángulo que cubre TODA la pantalla; el scissor limita el pase a la caja de cada control.
// Con p = (0,0), (2,0), (0,2), NDC = p*2-1 da (-1,-1), (3,-1), (-1,3): el triángulo desborda la pantalla y la tapa
// entera. Usar 0/1 daba (-1,-1), (1,-1), (-1,1), que solo cubre la mitad inferior izquierda.
// La Y del framebuffer va hacia abajo y la del clip hacia arriba: se voltea aquí para que la fila 0 del buffer (la que
// dibuja la CPU arriba) acabe arriba en la pantalla.
layout(location = 0) out vec2 v_uv;

void main() {
    const vec2 p = vec2(float((gl_VertexIndex & 1) * 2), float((gl_VertexIndex >> 1) * 2));
    v_uv = vec2(p.x * 0.5, 1.0 - p.y * 0.5);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
