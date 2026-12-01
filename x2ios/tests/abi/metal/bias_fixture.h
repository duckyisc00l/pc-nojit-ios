/* Depth bias: a full-screen triangle at z=0.5 against depth cleared 500 units
 * nearer, LESS. The unit is 2^-24 for D24 and, for D32F, 2^(exponent(max z)-23)
 * = 2^-24 here, so DepthBias=-1000 moves the triangle in front and without
 * bias it fails. The 500-unit margin keeps D24 quantization out of the test. */
static void bias_draw(ID3D11DeviceContext *ctx, ID3D11RasterizerState *raster, ID3D11RenderTargetView *rtv,
                      ID3D11DepthStencilView *dsv, ID3D11Texture2D *target, ID3D11Texture2D *read, DWORD expected, unsigned line)
{
    float black[4]={0,0,0,1}; ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,black);
    ID3D11DeviceContext_ClearDepthStencilView(ctx,dsv,D3D11_CLEAR_DEPTH,0.5f-500.0f/16777216.0f,0);
    ID3D11DeviceContext_RSSetState(ctx,raster);
    ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)target);
    check_pixels_at(ctx,read,4,4,expected,line);
}
static void check_depth_bias_format(ID3D11Device *dev,ID3D11DeviceContext *ctx,DXGI_FORMAT format)
{
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11Texture2D *target=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *read=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11Texture2D *depth=texture(dev,4,4,format,D3D11_USAGE_DEFAULT,D3D11_BIND_DEPTH_STENCIL,0);
    ID3D11RenderTargetView *rtv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)target,NULL,&rtv)));
    ID3D11DepthStencilView *dsv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateDepthStencilView(dev,(ID3D11Resource *)depth,NULL,&dsv)));
    ID3D11VertexShader *vs=NULL; ID3D11PixelShader *ps=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateVertexShader(dev,fixture_bias_vs,sizeof fixture_bias_vs,NULL,&vs)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_bias_ps,sizeof fixture_bias_ps,NULL,&ps)));
    static D3D11_RASTERIZER_DESC rd;   /* static: zeroed without a memset call */
    rd.FillMode=D3D11_FILL_SOLID; rd.CullMode=D3D11_CULL_NONE; rd.DepthClipEnable=TRUE;
    ID3D11RasterizerState *plain=NULL, *biased=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateRasterizerState(dev,&rd,&plain)));
    rd.DepthBias=-1000;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateRasterizerState(dev,&rd,&biased)));
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0); ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0);
    ID3D11DeviceContext_OMSetRenderTargets(ctx,1,&rtv,dsv);
    D3D11_VIEWPORT viewport={0,0,4,4,0,1}; ID3D11DeviceContext_RSSetViewports(ctx,1,&viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    bias_draw(ctx,plain,rtv,dsv,target,read,0xff000000u,__LINE__);
    bias_draw(ctx,biased,rtv,dsv,target,read,0xff00ff00u,__LINE__);
    bias_draw(ctx,plain,rtv,dsv,target,read,0xff000000u,__LINE__);   /* bias does not persist */
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11RasterizerState_Release(plain); ID3D11RasterizerState_Release(biased);
    ID3D11VertexShader_Release(vs); ID3D11PixelShader_Release(ps);
    ID3D11DepthStencilView_Release(dsv); ID3D11RenderTargetView_Release(rtv);
    ID3D11Texture2D_Release(depth); ID3D11Texture2D_Release(target); ID3D11Texture2D_Release(read);
}
static void check_depth_bias(ID3D11Device *dev,ID3D11DeviceContext *ctx)
{
    check_depth_bias_format(dev,ctx,DXGI_FORMAT_D32_FLOAT);
    check_depth_bias_format(dev,ctx,DXGI_FORMAT_D24_UNORM_S8_UINT);
}
