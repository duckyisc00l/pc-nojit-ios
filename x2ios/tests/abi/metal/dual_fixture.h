/* Dual-source blending: SRC1 factors take the pixel shader's second output.
 * White target, c0=(0,1,0,1), c1=(1,0.5,0,0.5):
 * rgb = c0*c1 + 1*(1-c1) = (0,1,1), alpha = 1*0.5 + 1*(1-0.5) = 1. */
static void check_dual_source(ID3D11Device *dev,ID3D11DeviceContext *ctx)
{
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11Texture2D *target=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *read=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11RenderTargetView *rtv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)target,NULL,&rtv)));
    float white[4]={1,1,1,1}; ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,white);
    ID3D11VertexShader *vs=NULL; ID3D11PixelShader *ps=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateVertexShader(dev,fixture_fullscreen_vs,sizeof fixture_fullscreen_vs,NULL,&vs)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_dual_ps,sizeof fixture_dual_ps,NULL,&ps)));
    D3D11_BLEND_DESC b={0}; b.RenderTarget[0].BlendEnable=TRUE;
    b.RenderTarget[0].SrcBlend=D3D11_BLEND_SRC1_COLOR; b.RenderTarget[0].DestBlend=D3D11_BLEND_INV_SRC1_COLOR; b.RenderTarget[0].BlendOp=D3D11_BLEND_OP_ADD;
    b.RenderTarget[0].SrcBlendAlpha=D3D11_BLEND_SRC1_ALPHA; b.RenderTarget[0].DestBlendAlpha=D3D11_BLEND_INV_SRC1_ALPHA; b.RenderTarget[0].BlendOpAlpha=D3D11_BLEND_OP_ADD;
    b.RenderTarget[0].RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11BlendState *blend=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateBlendState(dev,&b,&blend)));
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0); ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0);
    ID3D11DeviceContext_OMSetBlendState(ctx,blend,NULL,0xffffffffu);
    ID3D11DeviceContext_OMSetRenderTargets(ctx,1,&rtv,NULL);
    D3D11_VIEWPORT viewport={0,0,4,4,0,1}; ID3D11DeviceContext_RSSetViewports(ctx,1,&viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)target);
    check_pixels(ctx,read,4,4,0xffffff00u);
    /* The same blend into a target that also has a D24 depth buffer. */
    D3D11_TEXTURE2D_DESC dd={0}; dd.Width=4; dd.Height=4; dd.MipLevels=1; dd.ArraySize=1;
    dd.Format=DXGI_FORMAT_D24_UNORM_S8_UINT; dd.SampleDesc.Count=1; dd.Usage=D3D11_USAGE_DEFAULT; dd.BindFlags=D3D11_BIND_DEPTH_STENCIL;
    ID3D11Texture2D *depth=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateTexture2D(dev,&dd,NULL,&depth)));
    ID3D11DepthStencilView *dsv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateDepthStencilView(dev,(ID3D11Resource *)depth,NULL,&dsv)));
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,white);
    ID3D11DeviceContext_ClearDepthStencilView(ctx,dsv,D3D11_CLEAR_DEPTH,1.0f,0);
    ID3D11DeviceContext_OMSetRenderTargets(ctx,1,&rtv,dsv);
    ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)target);
    check_pixels(ctx,read,4,4,0xffffff00u);
    ID3D11DepthStencilView_Release(dsv); ID3D11Texture2D_Release(depth);
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11BlendState_Release(blend); ID3D11VertexShader_Release(vs); ID3D11PixelShader_Release(ps);
    ID3D11RenderTargetView_Release(rtv); ID3D11Texture2D_Release(target); ID3D11Texture2D_Release(read);
}
