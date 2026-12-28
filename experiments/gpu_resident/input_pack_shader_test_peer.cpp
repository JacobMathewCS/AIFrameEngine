#include "interop/baseline/input_pack_shader.h"

D3D12_SHADER_BYTECODE ShaderFromPeer() { return InputPackShader::Shared(); }