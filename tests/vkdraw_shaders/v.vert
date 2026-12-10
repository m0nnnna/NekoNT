#version 450
layout(push_constant) uniform PC { vec2 off; float scale; uint iters; vec4 color; } pc;
layout(location=0) out vec4 c;
void main(){ vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); gl_Position=vec4(p[gl_VertexIndex]*pc.scale+pc.off,0,1); c=pc.color; }
