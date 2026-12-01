

<!-- recovered: the original insertion point of the fragments below was not found in the rebuilt draft; appended in original time order -->
        if interface["stage"]=="ps" and any(o["location"]==1 for o in interface["outputs"]):
            # Second color output: a dual-source entry for SRC1 blend factors.
            run([ADAPTER,"input.dxbc","dual.metal","dual.json","--dual-source"],cwd=scratch)
            variant=json.loads((scratch/"dual.json").read_text(encoding="utf-8"))
            if any(variant[field]!=interface[field] for field in ("bindings","inputs","outputs")):
                raise RuntimeError("dual-source variant changed the original shader binding or stage interface")
            run([METAL/"metal.exe","-std=metal3.1","-mios-version-min=17.0","-fno-fast-math","-c",
                 "dual.metal","-o","dual.air"],cwd=scratch)
            objects.append("dual.air")
            interface["dual_source_entry"]="x2_dual_source"
            if not interface["early_fragment_tests"]:
                # Both at once: SRC1 blending into a target with a D24 depth buffer.
                run([ADAPTER,"input.dxbc","dual24.metal","dual24.json","--depth24","--dual-source"],cwd=scratch)
                variant=json.loads((scratch/"dual24.json").read_text(encoding="utf-8"))
                if any(variant[field]!=interface[field] for field in ("bindings","inputs","outputs")) or \
                   variant["depth24_buffer"]!=interface["depth24_buffer"]:
                    raise RuntimeError("D24 dual-source variant changed the shader interface")
                run([METAL/"metal.exe","-std=metal3.1","-mios-version-min=17.0","-fno-fast-math","-c",
                     "dual24.metal","-o","dual24.air"],cwd=scratch)
                objects.append("dual24.air")
                interface["dual_source_depth24_entry"]="x2_dual_source_depth24"
        run([METAL / "metallib.exe", *objects, "-o", "shader.metallib"], cwd=scratch)