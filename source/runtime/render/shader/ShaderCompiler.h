#ifndef MOERENGINE_SHADER_COMPILER_H
#define MOERENGINE_SHADER_COMPILER_H

#include "shader/ShaderCommon.h"

using ShaderCompilerOutput = Moer::Render::ShaderCompilerOutput;
using ShaderCompilerInput  = Moer::Render::ShaderCompilerInput;

class RENDER_API ShaderCompiler {
public:
    static void Init();

    // Preserve the owning pointer overload for existing clients of the render DLL.
    static ShaderCompilerOutput* Compile(const ShaderCompilerInput& input);
    static ShaderCompilerOutput  Compile(ShaderCompilerInput&& input);
};
#endif