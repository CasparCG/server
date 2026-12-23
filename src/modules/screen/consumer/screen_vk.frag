#version 450

#define COLOUR_SPACE_RGB                0
#define COLOUR_SPACE_DATAVIDEO_FULL     1
#define COLOUR_SPACE_DATAVIDEO_LIMITED  2

#define RANGE_16        (16.0f / 256.0f)
#define RANGE_235       (235.0f / 256.0f)
#define RANGE_HALF      (0.5f / 256.0f)
#define RANGE_LIMITED   ((235.0f - 16.0f) / 256.0f)

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D frame_tex;

layout(push_constant) uniform PushConstants
{
    int key_only;
    int colour_space;
    int window_width;
} pc;

mat3 rgb2yuv_709 = mat3(0.183f, -0.101f, 0.439f,  0.614f, -0.338f, -0.399f, 0.062f, 0.439f,-0.040f);

vec4 dtv_color(vec4 sample_color)
{
    sample_color.stp = rgb2yuv_709 * clamp(sample_color.rgb / (sample_color.a + 0.0000001f), 0.0f, 1.0f);
    return sample_color;
}

void main()
{
    // Mixer attachments store BGRA, matching the OpenGL accelerator.
    vec4 pixel = texture(frame_tex, uv).bgra;
    if (pc.key_only != 0) {
        color = vec4(pixel.aaa, 1.0f);
        return;
    }

    if (pc.colour_space == COLOUR_SPACE_DATAVIDEO_FULL) {
        pixel = dtv_color(pixel);
        float x_coord = uv.x * float(pc.window_width) * 0.5f;
        bool isEvenPixel = round(x_coord) - x_coord < 0.0f;
        vec4 pixel2 = dtv_color(texture(frame_tex, uv + (isEvenPixel ? vec2(1.0f / float(pc.window_width), 0.0f)
                                                                   : vec2(-1.0f / float(pc.window_width), 0.0f))).bgra);
        pixel.s = clamp((pixel.s * RANGE_LIMITED) + RANGE_16 + RANGE_HALF, RANGE_16, RANGE_235);
        pixel.t = clamp(((isEvenPixel ? pixel.t + pixel2.t : pixel.p + pixel2.p) * RANGE_LIMITED * 0.5f) + RANGE_HALF + 0.5f,
                        RANGE_16,
                        RANGE_235);
        pixel.p = clamp((pixel.a * RANGE_LIMITED) + RANGE_16 + RANGE_HALF, RANGE_16, RANGE_235);
    } else if (pc.colour_space == COLOUR_SPACE_DATAVIDEO_LIMITED) {
        pixel = dtv_color(pixel);
        float x_coord = uv.x * float(pc.window_width) * 0.5f;
        bool isEvenPixel = round(x_coord) - x_coord < 0.0f;
        vec4 pixel2 = dtv_color(texture(frame_tex, uv + (isEvenPixel ? vec2(1.0f / float(pc.window_width), 0.0f)
                                                                   : vec2(-1.0f / float(pc.window_width), 0.0f))).bgra);
        pixel.s = clamp(pixel.s + RANGE_HALF, 0.0f, 1.0f);
        pixel.t = clamp(((isEvenPixel ? pixel.t + pixel2.t : pixel.p + pixel2.p) * 0.5f) + RANGE_HALF + 0.5f, 0.0f, 1.0f);
        pixel.p = clamp(pixel.a + RANGE_HALF, 0.0f, 1.0f);
    }

    color = pixel;
}
