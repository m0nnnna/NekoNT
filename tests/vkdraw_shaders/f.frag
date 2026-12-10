#version 450
layout(push_constant) uniform PC { vec2 off; float scale; uint iters; vec4 color; } pc;
layout(location=0) in vec4 c;
layout(location=0) out vec4 o;
void main(){ vec4 a=c; for(uint i=0;i<pc.iters;i++) a=fract(a*1.0001+sin(a.yzwx)*0.5); o=a; }
