

            const char *kind;
            uint32_t slot, metal, id, size=0, dimension=0;
            const char *sampled=nullptr;
        };

                    description.dimension=dimension;
                    // A null SRV is backed at run time by a zero texture whose
                    // component type must match the MSL declaration.
                    auto base=compiler.get_type(image.type).basetype;
                    description.sampled=base==spirv_cross::SPIRType::Float?"float":base==spirv_cross::SPIRType::Int?"int":
                        base==spirv_cross::SPIRType::UInt?"uint":nullptr;
                    if (!description.sampled) throw std::runtime_error("unsupported image component type");
                }

                << ",\"depth\":" << (compiler.depth_resource(description.id)?"true":"false")
                << ",\"sampled\":" << json(description.sampled);

/* D3D links VS outputs to PS inputs per register component; Metal links
 * [[user(locnL_C)]] members and requires identical types. Following DXMT,
 * every non-built-in varying is a 4-component vector on both sides. VS
 * outputs are widened here (as upstream LowerIoPass does for PS outputs),
 * storing zero to unwritten components before each return. */
static void widen_vertex_outputs(ir::Builder& builder) {
    ir::SsaDef entry; std::vector<ir::SsaDef> outputs;
    auto [a,b]=builder.getDeclarations();
    for (auto iter=a;iter!=b;iter++) {
        if (iter->getOpCode()==ir::OpCode::eEntryPoint) entry=iter->getDef();
        if (iter->getOpCode()==ir::OpCode::eDclOutput) {
            if (!iter->getType().isBasicType()) throw std::runtime_error("arrayed vertex outputs are not implemented");
            outputs.push_back(iter->getDef());
        }
    }
    if (!entry) throw std::runtime_error("missing entry point");
    for (auto declaration:outputs) {
        auto oldType=builder.getOp(declaration).getType().getBaseType(0u);
        if (oldType.getVectorSize()==4u) continue;
        auto newType=ir::BasicType(oldType.getBaseType(),4u);
        std::vector<ir::SsaDef> uses; builder.getUses(declaration,uses);
        uint32_t written=0;
        for (auto use:uses) {
            const auto& op=builder.getOp(use);
            if (op.getOpCode()!=ir::OpCode::eOutputStore) continue;
            const auto& address=builder.getOpForOperand(op,1u);
            uint32_t shift=address?uint32_t(address.getOperand(0u)):0u;
            written|=((1u<<builder.getOpForOperand(op,2u).getType().getBaseType(0u).getVectorSize())-1u)<<shift;
        }
        builder.rewriteOp(declaration,ir::Op(builder.getOp(declaration)).setType(newType));
        for (auto use:uses) {
            const auto& op=builder.getOp(use);
            if (op.getOpCode()==ir::OpCode::eOutputLoad) {
                auto loadType=op.getType().getBaseType(0u);
                if (loadType.isVector()) {
                    ir::Op composite(ir::OpCode::eCompositeConstruct,loadType);
                    for (uint32_t i=0;i<loadType.getVectorSize();i++)
                        composite.addOperand(builder.addBefore(use,ir::Op::OutputLoad(loadType.getBaseType(),declaration,builder.makeConstant(i))));
                    builder.rewriteOp(use,std::move(composite));
                } else if (oldType.isScalar()) {
                    builder.rewriteOp(use,ir::Op::OutputLoad(loadType,declaration,builder.makeConstant(0u)));
                }
            } else if (op.getOpCode()==ir::OpCode::eOutputStore) {
                auto value=builder.getOpForOperand(op,2u).getDef();
                auto valueType=builder.getOpForOperand(op,2u).getType().getBaseType(0u);
                if (valueType.isVector()) {
                    for (uint32_t i=0;i<valueType.getVectorSize();i++) {
                        auto scalar=builder.addBefore(use,ir::Op::CompositeExtract(valueType.getBaseType(),value,builder.makeConstant(i)));
                        builder.addBefore(use,ir::Op::OutputStore(declaration,builder.makeConstant(i),scalar));
                    }
                    builder.remove(use);
                } else if (oldType.isScalar()) {
                    builder.rewriteOp(use,ir::Op::OutputStore(declaration,builder.makeConstant(0u),value));
                }
            }
        }
        for (auto ref=builder.getOpForOperand(entry,0u).getDef();ref;ref=builder.getNext(ref)) {
            const auto& op=builder.getOp(ref);
            if (op.getOpCode()==ir::OpCode::eReturn)
                for (uint32_t i=0;i<4;i++) if (!(written&(1u<<i)))
                    builder.addBefore(ref,ir::Op::OutputStore(declaration,builder.makeConstant(i),builder.makeConstantZero(newType.getBaseType())));
            if (op.getOpCode()==ir::OpCode::eFunctionEnd) break;
        }
    }
}

static std::string io_signature(const ir::IoMap& map) {

        auto inputs=ir::IoMap::forInputs(*builder), outputs=ir::IoMap::forOutputs(*builder,0);
        if (vertex) widen_vertex_outputs(*builder);


        compiler.set_msl_options(msl_options);
        if (!vertex) for (const auto& input:compiler.get_shader_resources().stage_inputs) {
            MSLShaderInterfaceVariable variable={};
            variable.location=compiler.get_decoration(input.id,spv::DecorationLocation);
            variable.component=compiler.get_decoration(input.id,spv::DecorationComponent);
            variable.vecsize=4; compiler.add_msl_shader_input(variable);
        }


        if (argc<4 || argc>6) throw std::runtime_error("usage: shader_convert input.dxbc output.metal interface.json [--depth24] [--dual-source]");
        bool depth24=false, dual=false;
        for (int i=4;i<argc;i++) {
            std::string option=argv[i];
            if (option=="--depth24" && !depth24) depth24=true;
            else if (option=="--dual-source" && !dual) dual=true;
            else throw std::runtime_error("unknown conversion option");
        }

        if (vertex && (depth24 || dual)) throw std::runtime_error("D24 and dual-source variants require PS");

        if (dual) {
            // Dual-source blending: D3D blends with o0 and o1 when the blend
            // state names SRC1 factors; Metal reads the second source from
            // [[color(0), index(1)]]. Only render target 0 takes part.
            bool second=false;
            for (const auto& output:compiler.get_shader_resources().stage_outputs) {
                if (compiler.get_decoration(output.id,spv::DecorationLocation)!=1) continue;
                compiler.set_decoration(output.id,spv::DecorationLocation,0);
                compiler.set_decoration(output.id,spv::DecorationIndex,1);
                second=true;
            }
            if (!second) throw std::runtime_error("dual-source variant requires a second color output");
            compiler.rename_entry_point(compiler.get_entry_points_and_stages().front().name,
                                        depth24?"x2_dual_source_depth24":"x2_dual_source",spv::ExecutionModelFragment);
        }
        auto resources=compiler.get_shader_resources();
        bool coverage=false;