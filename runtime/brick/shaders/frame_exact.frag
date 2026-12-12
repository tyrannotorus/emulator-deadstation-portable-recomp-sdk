#version 450
// A part of an image the picture's own size, pixel for pixel: each page pixel reads its texel, no filter's worth of arithmetic
// and no clamp, on every pixel of every frame. uvMin: the texel's offset from the page pixel (video.cpp, whole numbers).
precision mediump float;
layout(binding = 0) uniform mediump sampler2D tex;
layout(push_constant) uniform Frame { highp vec2 uvOffset; highp vec2 uvScale; highp vec2 uvMin; highp vec2 uvMax; } frame;
layout(location = 0) in highp vec2 uv;
layout(location = 0) out vec4 color;

void main()
{
	color = vec4(texelFetch(tex, ivec2(gl_FragCoord.xy + frame.uvMin), 0).rgb, 1.0);
}
