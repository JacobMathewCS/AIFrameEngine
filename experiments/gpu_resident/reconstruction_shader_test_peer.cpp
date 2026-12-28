#include "reconstruction_shader.h"

D3D12_SHADER_BYTECODE ReconstructionShaderFromPeer(ReconstructionShader::Stage stage) {
    return ReconstructionShader::Shared(stage);
}