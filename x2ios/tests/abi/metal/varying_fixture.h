/* Packed varyings: two VS outputs share a register and the PS reads a
 * float4 output as float2. D3D links them per register component. */
static void check_varyings(ID3D11Device *dev,ID3D11DeviceContext *ctx)
{
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11Texture2D *target=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *read=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11RenderTargetView *rtv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)target,NULL,&rtv)));
    ID3D11VertexShader *vs=NULL; ID3D11PixelShader *ps=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateVertexShader(dev,fixture_varying_vs,sizeof fixture_varying_vs,NULL,&vs)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_varying_ps,sizeof fixture_varying_ps,NULL,&ps)));
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0); ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0);
    ID3D11DeviceContext_OMSetRenderTargets(ctx,1,&rtv,NULL);
    D3D11_VIEWPORT viewport={0,0,4,4,0,1}; ID3D11DeviceContext_RSSetViewports(ctx,1,&viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)target);
    check_pixels(ctx,read,4,4,0xffc08040u);
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11VertexShader_Release(vs); ID3D11PixelShader_Release(ps);
    ID3D11RenderTargetView_Release(rtv); ID3D11Texture2D_Release(target); ID3D11Texture2D_Release(read);
}
