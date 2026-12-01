/* GenerateMips through a view of one array slice: that slice gets its chain
 * filtered down from level 0, the other slice keeps its lower levels. */
static void check_generate_mips(ID3D11Device *dev,ID3D11DeviceContext *ctx)
{
    D3D11_TEXTURE2D_DESC d={0}; d.Width=8; d.Height=8; d.MipLevels=4; d.ArraySize=2;
    d.Format=DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count=1; d.Usage=D3D11_USAGE_DEFAULT;
    d.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE; d.MiscFlags=D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ID3D11Texture2D *t=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateTexture2D(dev,&d,NULL,&t)));
    DWORD texels[64];
    for (UINT slice=0;slice<2;slice++) for (UINT mip=0;mip<4;mip++) {
        /* Level 0: green (slice 0) / red (slice 1); lower levels: blue. */
        DWORD value=mip?0xffff0000u:slice?0xff0000ffu:0xff00ff00u;
        for (UINT i=0;i<64;i++) texels[i]=value;
        ID3D11DeviceContext_UpdateSubresource(ctx,(ID3D11Resource *)t,mip+slice*4,NULL,texels,32,0);
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC v={0}; v.Format=d.Format; v.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray.MostDetailedMip=0; v.Texture2DArray.MipLevels=(UINT)-1;
    v.Texture2DArray.FirstArraySlice=0; v.Texture2DArray.ArraySize=1;
    ID3D11ShaderResourceView *srv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource *)t,&v,&srv)));
    ID3D11DeviceContext_GenerateMips(ctx,srv);
    ID3D11Texture2D *read=texture(dev,1,1,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11DeviceContext_CopySubresourceRegion(ctx,(ID3D11Resource *)read,0,0,0,0,(ID3D11Resource *)t,3,NULL);
    check_pixels(ctx,read,1,1,0xff00ff00u);
    ID3D11DeviceContext_CopySubresourceRegion(ctx,(ID3D11Resource *)read,0,0,0,0,(ID3D11Resource *)t,3+1*4,NULL);
    check_pixels(ctx,read,1,1,0xffff0000u);
    ID3D11ShaderResourceView_Release(srv); ID3D11Texture2D_Release(t); ID3D11Texture2D_Release(read);
}
