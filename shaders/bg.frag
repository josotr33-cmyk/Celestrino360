#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(set = 0, binding = 0) uniform sampler2D u_art;

layout(push_constant) uniform Push {
	vec4 accent; // rgb = dominant accent, w = bass
	vec4 params; // x = phase, y = mid, z = cover_bg_strength (0..1), w = cover_blur_radius
} pc;

void main()
{
	// Deep obsidian-navy vertical + diagonal base gradient
	vec3 top_col = vec3(0.035, 0.052, 0.095);
	vec3 bot_col = vec3(0.020, 0.028, 0.052);
	vec3 col = mix(top_col, bot_col, v_uv.y);

	float phase = pc.params.x;
	float bass = pc.accent.w;
	float mid = pc.params.y;

	// Soft drifting glow orb behind the Now Playing card (right side)
	vec2 orb1 = vec2(0.76 + 0.03 * cos(phase), 0.36 + 0.04 * sin(phase));
	vec2 d1 = (v_uv - orb1) * vec2(1.777, 1.0);
	float g1 = exp(-dot(d1, d1) * 2.4) * (0.16 + 0.14 * bass);
	col += pc.accent.rgb * g1;

	// Cool cyan/indigo secondary ambient orb (bottom-left)
	vec2 orb2 = vec2(0.22 - 0.03 * sin(phase), 0.78 + 0.03 * cos(phase));
	vec2 d2 = (v_uv - orb2) * vec2(1.777, 1.0);
	float g2 = exp(-dot(d2, d2) * 2.8) * (0.09 + 0.06 * mid);
	col += vec3(0.10, 0.42, 0.88) * g2;

	// Optional full-screen aspect-correct album cover wallpaper (Layouts 2 & 3)
	float cover_amt = pc.params.z;
	if (cover_amt > 0.01) {
		vec2 cuv = vec2(v_uv.x, (v_uv.y - 0.5) * 0.5625 + 0.5);
		float br = pc.params.w;
		vec3 c0 = texture(u_art, cuv).rgb;
		vec3 c1 = texture(u_art, cuv + vec2( br,  br * 0.5625)).rgb;
		vec3 c2 = texture(u_art, cuv + vec2(-br,  br * 0.5625)).rgb;
		vec3 c3 = texture(u_art, cuv + vec2( br, -br * 0.5625)).rgb;
		vec3 c4 = texture(u_art, cuv + vec2(-br, -br * 0.5625)).rgb;
		vec3 cover_col = c0 * 0.36 + (c1 + c2 + c3 + c4) * 0.16;

		// Balanced readability scrim: slightly darker behind the left menu, richer on the right
		float side_dim = mix(0.84, 1.06, v_uv.x);
		vec3 wall = cover_col * (0.50 + 0.06 * bass) * side_dim + pc.accent.rgb * (0.04 + 0.04 * bass);
		col = mix(col, wall, cover_amt);
	}

	// Subtle vignette around screen edges
	vec2 vc = v_uv - vec2(0.5, 0.5);
	float vig = clamp(1.0 - dot(vc, vc) * 0.45, 0.65, 1.0);
	o_color = vec4(col * vig, 1.0);
}
