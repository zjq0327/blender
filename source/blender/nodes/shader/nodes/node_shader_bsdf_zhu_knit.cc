/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_bsdf_zhu_knit_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Color>("Color"_ustr).default_value({0.8f, 0.8f, 0.8f, 1.0f});
  b.add_output<decl::Shader>("BSDF"_ustr);
}

}  // namespace nodes::node_shader_bsdf_zhu_knit_cc

void register_node_type_sh_bsdf_zhu_knit()
{
  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeBsdfZhuKnit"_ustr);
  ntype.ui_name = "Zhu Knit BSDF";
  ntype.ui_description = "Lambert reference for the Zhu knit reflection model";
  ntype.enum_name_legacy = "BSDF_ZHU_KNIT";
  ntype.nclass = NODE_CLASS_SHADER;
  ntype.declare = nodes::node_shader_bsdf_zhu_knit_cc::node_declare;
  ntype.gather_link_search_ops = search_link_ops_for_shader_bsdf_node;
  ntype.add_ui_poll = object_cycles_shader_nodes_poll;
  ntype.default_width = bke::NodeWidth::_160;

  bke::node_register_type(ntype);
}

}  // namespace blender
