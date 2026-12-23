// vpreplay_unit: a D3D-style vertex shader (as DXVK/vkd3d-proton's come: loose outputs, SV_ViewportArrayIndex)
struct VSOut { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; float4 col : COLOR0; };
VSOut main(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.vp = iid;
    o.col = float4(1, 0, 0, 1);
    if (iid > 7) return o; // a second return
    o.col.g = 1;
    return o;
}
