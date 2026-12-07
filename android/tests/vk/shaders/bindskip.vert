#version 450
layout(set = 0, binding = 0) uniform V { vec4 v; } uv;
layout(location = 0) in vec4 aPos;
layout(location = 0) out vec4 col;
void main() {
    col = vec4(uv.v.x, 0.0, 0.0, 1.0);
    gl_Position = aPos;
}
