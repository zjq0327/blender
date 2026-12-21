/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_bsdf_thread_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  const bNodeTree *ntree = b.tree_or_null();
  const bool is_gpu_internal = ntree && (ntree->flag & NTREE_IS_GPU_SHADER_INTERNAL);

  b.use_custom_socket_order();
  b.add_output<decl::Shader>("BSDF"_ustr)
      .description("Combined thread scattering for Material Output Surface on Cycles curves");

  b.add_input<decl::Color>("Dye Color"_ustr)
      .default_value({0.14f, 0.135f, 0.155f, 1.0f})
      .description("Linear RGB transmittance through 20 micrometers at unit dye strength");
  b.add_input<decl::Float>("Dye Strength"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(10.0f)
      .description("Relative dye concentration. Zero disables absorption");
  b.add_input<decl::Float>("Diameter (µm)"_ustr)
      .default_value(16.31f)
      .min(0.001f)
      .max(1000.0f)
      .description("Reference filament diameter for absorption. Curve radius sets thread width");
  b.add_input<decl::Float>("IOR"_ustr)
      .default_value(1.5f)
      .min(1.0f)
      .max(1000.0f)
      .description("Index of refraction of the filament relative to air");
  b.add_input<decl::Float>("Weight"_ustr).available(is_gpu_internal);

  PanelDeclarationBuilder &roughness = b.add_panel("Lobe Roughness"_ustr);
  roughness.add_input<decl::Vector>("Longitudinal Roughness"_ustr)
      .default_value({0.22f, 0.30f, 0.42f})
      .min(0.0f)
      .max(1.0f)
      .description("Spread along the thread for R, TT and TRT, in that order");
  roughness.add_input<decl::Vector>("Azimuthal Roughness"_ustr)
      .default_value({0.25f, 0.38f, 0.55f})
      .min(0.0f)
      .max(1.0f)
      .description("Spread around the thread for R, TT and TRT, in that order");

  PanelDeclarationBuilder &scales = b.add_panel("Angular Coefficients"_ustr).default_closed(true);
  scales.add_input<decl::Vector>("R0"_ustr)
      .default_value({-0.10f, -0.16f, 0.34f})
      .description("Low-order backscattering scale X*c*c + Y*c + Z, where c is the cosine of "
                   "the longitudinal angle");
  scales.add_input<decl::Float>("R1"_ustr)
      .default_value(0.54f)
      .min(0.0f)
      .description("Forward scattering scale at normal incidence");
  scales.add_input<decl::Vector>("R2"_ustr)
      .default_value({7.0f, 1.6f, 0.02f})
      .description(
          "High-order backscattering scale 1/(X*c + Y) + Z. Set to (0, 1, -1) to disable");
}

static int node_shader_gpu_bsdf_thread(GPUMaterial *mat,
                                       bNode *node,
                                       bNodeExecData * /*execdata*/,
                                       GPUNodeStack *in,
                                       GPUNodeStack *out)
{
  GPU_material_flag_set(mat, GPU_MATFLAG_DIFFUSE);
  return GPU_stack_link(mat, node, "node_bsdf_thread", in, out);
}

}  // namespace nodes::node_shader_bsdf_thread_cc

void register_node_type_sh_bsdf_thread()
{
  namespace file_ns = nodes::node_shader_bsdf_thread_cc;

  static bke::bNodeType ntype;
  sh_node_type_base(&ntype, "ShaderNodeBsdfThread"_ustr, SH_NODE_BSDF_THREAD);
  ntype.ui_name = "Thread BSDF";
  ntype.ui_description = "Model a bundle of fibers as one scattering curve in Cycles";
  ntype.enum_name_legacy = "BSDF_THREAD";
  ntype.nclass = NODE_CLASS_SHADER;
  ntype.declare = file_ns::node_declare;
  ntype.gather_link_search_ops = search_link_ops_for_shader_bsdf_node;
  ntype.add_ui_poll = object_cycles_shader_nodes_poll;
  ntype.default_width = bke::NodeWidth::_240;
  ntype.gpu_fn = file_ns::node_shader_gpu_bsdf_thread;

  bke::node_register_type(ntype);
}

}  // namespace blender
