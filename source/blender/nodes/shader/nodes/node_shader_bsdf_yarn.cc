/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_bsdf_yarn_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  const bNodeTree *ntree = b.tree_or_null();
  const bool is_gpu_internal = ntree && (ntree->flag & NTREE_IS_GPU_SHADER_INTERNAL);

  b.add_input<decl::Color>("Color"_ustr).default_value({0.8f, 0.8f, 0.8f, 1.0f});
  b.add_input<decl::Vector>("Normal"_ustr).hide_value();
  b.add_input<decl::Float>("Weight"_ustr).available(is_gpu_internal);
  b.add_output<decl::Shader>("BSDF"_ustr);
}

static int node_shader_gpu_bsdf_yarn(GPUMaterial *mat,
                                     bNode *node,
                                     bNodeExecData * /*execdata*/,
                                     GPUNodeStack *in,
                                     GPUNodeStack *out)
{
  if (!in[1].link) {
    GPU_link(mat, "world_normals_get", &in[1].link);
  }

  GPU_material_flag_set(mat, GPU_MATFLAG_DIFFUSE);

  return GPU_stack_link(mat, node, "node_bsdf_yarn", in, out);
}

}  // namespace nodes::node_shader_bsdf_yarn_cc

void register_node_type_sh_bsdf_yarn()
{
  namespace file_ns = nodes::node_shader_bsdf_yarn_cc;

  static bke::bNodeType ntype;
  sh_node_type_base(&ntype, "ShaderNodeBsdfYarn"_ustr, SH_NODE_BSDF_YARN);
  ntype.ui_name = "Yarn BSDF";
  ntype.ui_description = "Yarn reflection using a Lambertian reference model";
  ntype.enum_name_legacy = "BSDF_YARN";
  ntype.nclass = NODE_CLASS_SHADER;
  ntype.declare = file_ns::node_declare;
  ntype.gather_link_search_ops = search_link_ops_for_shader_bsdf_node;
  ntype.add_ui_poll = object_cycles_shader_nodes_poll;
  ntype.default_width = bke::NodeWidth::_160;
  ntype.gpu_fn = file_ns::node_shader_gpu_bsdf_yarn;

  bke::node_register_type(ntype);
}

}  // namespace blender
