// Copies the depth channel of the game's d32s8 depth buffer (read through an
// R32_FLOAT_X8X24_TYPELESS view) into an r32f texture DLSS can read. Reversed depth is kept as is.
Texture2D<float> g_depth : register(t0);
RWTexture2D<float> g_out : register(u0);

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    uint w, h;
    g_out.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    g_out[id] = g_depth.Load(int3(id, 0));
}
