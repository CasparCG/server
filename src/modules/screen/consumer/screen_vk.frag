#version 450

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D frame_tex;

void main()
{
    // Mixer attachments store BGRA, matching the OpenGL accelerator.
    color = texture(frame_tex, uv).bgra;
}
