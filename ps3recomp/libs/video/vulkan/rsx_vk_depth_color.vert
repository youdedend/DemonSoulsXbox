#version 450
// depth_as_color's full-screen triangle (rsx_vulkan_backend.c, vk_eng_depth_as_color).
void main()
{
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
