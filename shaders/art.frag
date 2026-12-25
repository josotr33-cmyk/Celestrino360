#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(set = 0, binding = 0) uniform sampler2D u_art;

layout(push_constant) uniform Push {
	vec4 accent;
	vec4 params;
} pc;

void main()
{
	// Rounded square mask in UV space (0..1)
	vec2 p = v_uv - vec2(0.5, 0.5);
	float rad = pc.params.z;
	vec2 q = abs(p) - vec2(0.5 - rad, 0.5 - rad);
	vec2 qo = max(q, vec2(0.0, 0.0));
	float sd = sqrt(qo.x * qo.x + qo.y * qo.y) + min(max(q.x, q.y), 0.0) - rad;
	float card_alpha = clamp((0.004 - sd) * 240.0, 0.0, 1.0);

	// Sampled album artwork with subtle top sheen
	vec3 tex_col = texture(u_art, v_uv).rgb;
	float sheen = clamp(1.0 - (v_uv.x * 0.4 + v_uv.y * 0.8), 0.0, 1.0) * 0.06;
	vec3 art_col = tex_col + vec3(sheen, sheen, sheen);

	// Procedural dark vinyl disc with spinning sheen & pulsing neon center label
	float r = sqrt(p.x * p.x + p.y * p.y);
	float angle = pc.params.y;
	float bass = pc.accent.w;
	float c = cos(angle);
	float s = sin(angle);
	vec2 rp = vec2(p.x * c - p.y * s, p.x * s + p.y * c);

	// Card dark background behind disc
	vec3 vinyl_bg = mix(vec3(0.07, 0.10, 0.16), vec3(0.04, 0.06, 0.11), v_uv.y);
	// Soft ambient halo behind disc
	float halo = exp(-r * r * 10.0) * (0.28 + 0.25 * bass);
	vinyl_bg += pc.accent.rgb * halo;

	// Disc body (r < 0.42)
	float disc_mask = clamp((0.42 - r) * 180.0, 0.0, 1.0);
	// Concentric groove pattern (keep sin argument small by using fract)
	float groove = 0.5 + 0.5 * cos((fract(r * 26.0) - 0.5) * 6.28318);
	// Diagonal specular gleam on spinning vinyl
	float gleam = clamp(1.0 - abs(rp.x + rp.y) * 5.0, 0.0, 1.0);
	gleam = gleam * gleam * 0.22;
	vec3 disc_col = vec3(0.055, 0.065, 0.085) + vec3(0.025, 0.03, 0.04) * groove + vec3(gleam, gleam, gleam);

	// Neon accent ring around label (r ~ 0.16..0.185)
	float ring = clamp(1.0 - abs(r - 0.172) * 90.0, 0.0, 1.0);
	// Inner label (r < 0.16)
	float label_mask = clamp((0.162 - r) * 180.0, 0.0, 1.0);
	vec3 label_col = mix(pc.accent.rgb * 0.72, pc.accent.rgb * 1.15, clamp(0.5 + rp.y * 3.0, 0.0, 1.0));
	// Center spindle hole (r < 0.032)
	float hole_mask = clamp((0.034 - r) * 200.0, 0.0, 1.0);

	vec3 proc_col = mix(vinyl_bg, disc_col, disc_mask);
	proc_col = mix(proc_col, label_col, label_mask);
	proc_col += pc.accent.rgb * ring * (0.45 + 0.35 * bass);
	proc_col = mix(proc_col, vec3(0.03, 0.04, 0.07), hole_mask);

	// Outer rim highlight on disc
	float rim = clamp(1.0 - abs(r - 0.415) * 140.0, 0.0, 1.0) * 0.25;
	proc_col += pc.accent.rgb * rim;

	vec3 final_col = mix(proc_col, art_col, pc.params.x);
	o_color = vec4(final_col, card_alpha);
}
