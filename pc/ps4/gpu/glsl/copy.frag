#version 430
/* glCopyImageSubData: d = source position - destination position */
layout(binding = 0) uniform sampler2D t;
uniform ivec2 d;
layout(location = 0) out vec4 o;
void main() { o = texelFetch(t, ivec2(gl_FragCoord.xy) + d, 0); }
