#version 450
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_local;
layout(location = 2) in vec4 v_rect;
layout(location = 0) out vec4 o_color;

void main()
{
	vec2 half_size = v_rect.xy;
	float radius = v_rect.z;
	float border = v_rect.w;

	vec2 q = abs(v_local) - (half_size - vec2(radius, radius));
	vec2 qo = max(q, vec2(0.0, 0.0));
	float d = sqrt(qo.x * qo.x + qo.y * qo.y) + min(max(q.x, q.y), 0.0) - radius;

	float outer_a = clamp(0.5 - d, 0.0, 1.0);
	float inner_a = clamp(0.5 - (d + border), 0.0, 1.0);
	float is_border = step(0.05, border);
	float alpha = mix(outer_a, clamp(outer_a - inner_a, 0.0, 1.0), is_border);

	o_color = vec4(v_color.rgb, v_color.a * alpha);
}
