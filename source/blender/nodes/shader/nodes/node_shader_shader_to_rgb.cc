/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_shader_to_rgb_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Shader>("Shader"_ustr);
  b.add_output<decl::Color>("Color"_ustr);
  b.add_output<decl::Float>("Alpha"_ustr);
}

static int node_shader_gpu_shadertorgb(GPUMaterial *mat,
                                       bNode *node,
                                       bNodeExecData * /*execdata*/,
                                       GPUNodeStack *in,
                                       GPUNodeStack *out)
{
  GPU_material_flag_set(mat, GPU_MATFLAG_SHADER_TO_RGBA);

  return GPU_stack_link(mat, node, "node_shader_to_rgba", in, out);
}

}  // namespace nodes::node_shader_shader_to_rgb_cc

/* node type definition */
void register_node_type_sh_shadertorgb()
{
  namespace file_ns = nodes::node_shader_shader_to_rgb_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeShaderToRGB"_ustr, SH_NODE_SHADERTORGB);
  ntype.ui_name = "Shader to RGB";
  ntype.ui_description =
      "Convert rendering effect (such as light and shadow) to color. Typically used for "
      "non-photorealistic rendering, to apply additional effects on the output of BSDFs.\nNote: "
      "only supported in EEVEE";
  ntype.enum_name_legacy = "SHADERTORGB";
  ntype.nclass = NODE_CLASS_CONVERTER;
  ntype.declare = file_ns::node_declare;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_shader_gpu_shadertorgb;

  bke::node_register_type(ntype);
}

/* Evaluate the linked skin in a dedicated shader-to-color branch. This gives the
 * weave access to individual lights before the skin closures are accumulated. */
namespace nodes::node_shader_stocking_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Shader>("Skin"_ustr);
  b.add_input<decl::Float>("Mask"_ustr).default_value(1.0f).min(0.0f).max(1.0f);
  b.add_input<decl::Float>("Stretch (%)"_ustr).default_value(15.0f).min(15.0f).max(70.0f);
  b.add_input<decl::Vector>("Warp"_ustr).default_value({0.0f, 0.0f, 1.0f})
      .description("World-space +V axis of the weave");
  b.add_input<decl::Vector>("Weft"_ustr).default_value({0.0f, 0.0f, 0.0f})
      .description("World-space +U stretch axis. Zero infers a right-handed frame");
  b.add_input<decl::Float>("View"_ustr).default_value(0.0f).min(0.0f).max(7.0f)
      .description("0 combined, 1 bare, 2 skin, 3 fiber, 4 K, 5 F, 6 local view, 7 stretch");
  b.add_output<decl::Color>("Color"_ustr);
}

static int gpu(GPUMaterial *mat, bNode *node, bNodeExecData *, GPUNodeStack *in, GPUNodeStack *out)
{
  GPU_material_flag_set(mat, GPU_MATFLAG_SHADER_TO_RGBA);
  GPU_material_flag_set(mat, GPU_MATFLAG_STOCKING);
  GPU_material_flag_set(mat, GPU_MATFLAG_DIFFUSE);
  return GPU_stack_link(mat, node, "node_stocking", in, out);
}

}  // namespace nodes::node_shader_stocking_cc

void register_node_type_sh_stocking()
{
  static bke::bNodeType ntype;
  sh_node_type_base(&ntype, "ShaderNodeStocking"_ustr, SH_NODE_STOCKING);
  ntype.ui_name = "Stocking";
  ntype.ui_description = "Shade a plain weave over an existing skin shader in EEVEE";
  ntype.enum_name_legacy = "STOCKING";
  ntype.nclass = NODE_CLASS_CONVERTER;
  ntype.declare = nodes::node_shader_stocking_cc::node_declare;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;
  ntype.default_width = bke::NodeWidth::_240;
  ntype.gpu_fn = nodes::node_shader_stocking_cc::gpu;
  bke::node_register_type(ntype);
}

}  // namespace blender
