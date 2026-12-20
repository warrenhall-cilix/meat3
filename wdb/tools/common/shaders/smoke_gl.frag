#version 450
// wdb_smoke afr_gamelike: the G-buffer pass's fragment shader (the colour smoke_gl.vert read from the per-frame data ring).
layout(location = 0) flat in vec4 col;
layout(location = 0) out vec4 o;

void main() { o = col; }
