

    uint32_t bound=binary[3], entry=0, floating=0, vec4=0, uint_type=0, zero=0, one=0, ext=0, coord=0, depth=0;

        if ((i[0]&0xffff)==spv::OpConstant && i[1]==uint_type && i[3]==0) zero=i[2];
        if ((i[0]&0xffff)==spv::OpConstant && i[1]==uint_type && i[3]==1) one=i[2];
    }

    if (!zero) { zero=id(); globals.push_back(inst(spv::OpConstant,{uint_type,zero,0})); }
    if (!one) { one=id(); globals.push_back(inst(spv::OpConstant,{uint_type,one,1})); }

    // member 0: viewport depth range in xy; member 1: depth bias as
    // (constant, slope scale, lower bound, upper bound) of the total bias.
    globals.push_back(inst(spv::OpTypeStruct,{range_type,vec4,vec4}));

    decorations.push_back(inst(spv::OpMemberDecorate,{range_type,0,spv::DecorationOffset,0}));
    decorations.push_back(inst(spv::OpMemberDecorate,{range_type,1,spv::DecorationOffset,16}));

    uint32_t coordinate=id(),z=id(),address=id(),limits=id(),low=id(),high=id(),clamped=id();
    uint32_t bias_address=id(),bias=id(),constant=id(),slope=id(),lower=id(),upper=id();
    uint32_t dx=id(),dy=id(),adx=id(),ady=id(),max_slope=id(),total=id(),bounded=id(),biased=id();
    initialize.push_back(inst(spv::OpLoad,{vec4,coordinate,coord}));
    initialize.push_back(inst(spv::OpCompositeExtract,{floating,z,coordinate,2}));
    initialize.push_back(inst(spv::OpAccessChain,{plane_pointer,address,range,zero}));
    initialize.push_back(inst(spv::OpLoad,{vec4,limits,address}));
    initialize.push_back(inst(spv::OpCompositeExtract,{floating,low,limits,0}));
    initialize.push_back(inst(spv::OpCompositeExtract,{floating,high,limits,1}));
    // D3D depth bias applies to the interpolated depth only; a shader that
    // writes SV_Depth overwrites this initial value, as D3D ignores the bias
    // for shader depth. Derivatives are taken here, in uniform control flow.
    initialize.push_back(inst(spv::OpAccessChain,{plane_pointer,bias_address,range,one}));
    initialize.push_back(inst(spv::OpLoad,{vec4,bias,bias_address}));
    initialize.push_back(inst(spv::OpCompositeExtract,{floating,constant,bias,0}));
    initialize.push_back(inst(spv::OpCompositeExtract,{floating,slope,bias,1}));
    initialize.push_back(inst(spv::OpCompositeExtract,{floating,lower,bias,2}));
    initialize.push_back(inst(spv::OpCompositeExtract,{floating,upper,bias,3}));
    initialize.push_back(inst(spv::OpDPdx,{floating,dx,z}));
    initialize.push_back(inst(spv::OpDPdy,{floating,dy,z}));
    initialize.push_back(inst(spv::OpExtInst,{floating,adx,ext,GLSLstd450FAbs,dx}));
    initialize.push_back(inst(spv::OpExtInst,{floating,ady,ext,GLSLstd450FAbs,dy}));
    initialize.push_back(inst(spv::OpExtInst,{floating,max_slope,ext,GLSLstd450FMax,adx,ady}));
    initialize.push_back(inst(spv::OpExtInst,{floating,total,ext,GLSLstd450Fma,slope,max_slope,constant}));
    initialize.push_back(inst(spv::OpExtInst,{floating,bounded,ext,GLSLstd450FClamp,total,lower,upper}));
    initialize.push_back(inst(spv::OpFAdd,{floating,biased,z,bounded}));
    initialize.push_back(inst(spv::OpExtInst,{floating,clamped,ext,GLSLstd450FClamp,biased,low,high}));