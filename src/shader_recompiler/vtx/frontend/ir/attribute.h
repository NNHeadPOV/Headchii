// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "shader_recompiler/frontend/ir/attribute.h"

namespace VtxShader::IR {
using Shader::IR::Attribute;
using Shader::IR::NUM_GENERICS;
using Shader::IR::NUM_FIXEDFNCTEXTURE;
using Shader::IR::IsGeneric;
using Shader::IR::IsLegacyAttribute;
using Shader::IR::GenericAttributeIndex;
using Shader::IR::GenericAttributeElement;
using Shader::IR::NameOf;
}
