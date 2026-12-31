// One triangle that covers the viewport. The texture coordinate is 0 at the top left corner.
#ifdef XESL_LANGUAGE_GLSL
layout(location = 0) out vec2 xe_out_texcoord;

void main() {
  xe_out_texcoord = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
  gl_Position = vec4(xe_out_texcoord * 2.0 - 1.0, 0.0, 1.0);
}
#else
struct XeFullscreenOutput {
  float2 texcoord : TEXCOORD0;
  float4 position : SV_Position;
};

XeFullscreenOutput main(uint xe_vertex_id : SV_VertexID) {
  XeFullscreenOutput output;
  output.texcoord = float2((xe_vertex_id << 1) & 2, xe_vertex_id & 2);
  output.position = float4(output.texcoord * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
  return output;
}
#endif
