#version 450
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_local;
layout(location = 3) in vec4 a_rect;

layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_local;
layout(location = 2) out vec4 v_rect;

layout(push_constant) uniform Push {
	vec4 to_clip;
} pc;

void main()
{
	gl_Position = vec4(a_pos * pc.to_clip.xy + pc.to_clip.zw, 0.0, 1.0);
	v_color = a_color;
	v_local = a_local;
	v_rect = a_rect;
}
