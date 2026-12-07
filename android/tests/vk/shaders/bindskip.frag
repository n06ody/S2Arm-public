#version 450
layout(set = 1, binding = 0) uniform F { vec4 f; } uf;
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 out_color;
void main() {
    out_color = vec4(col.r, uf.f.y, 0.0, 1.0);
}
