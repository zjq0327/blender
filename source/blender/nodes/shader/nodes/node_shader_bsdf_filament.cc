/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_bsdf_filament_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  const bNodeTree *ntree = b.tree_or_null();
  const bool is_gpu_internal = ntree && (ntree->flag & NTREE_IS_GPU_SHADER_INTERNAL);

  b.use_custom_socket_order();
  b.add_output<decl::Shader>("BSDF"_ustr)
      .description("Filament boundary for Material Output Surface");
  b.add_output<decl::Shader>("Volume"_ustr)
      .translation_context(BLT_I18NCONTEXT_ID_ID)
      .description("Interior absorption and scattering for Material Output Volume");

  b.add_default_layout();
  b.add_input<decl::Color>("Dye Color"_ustr)
      .default_value({1.0f, 1.0f, 1.0f, 1.0f})
      .description("Linear RGB transmittance through 20 micrometers at unit dye strength");
  b.add_input<decl::Float>("Dye Strength"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(10.0f)
      .description("Relative dye concentration. Zero disables absorption");
  b.add_input<decl::Float>("Roughness"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Roughness of the filament surface");
  b.add_input<decl::Float>("IOR"_ustr)
      .default_value(1.5f)
      .min(0.001f)
      .max(1000.0f)
      .description("Index of refraction of the filament relative to air");
  b.add_input<decl::Vector>("Normal"_ustr).hide_value();
  b.add_input<decl::Float>("Deluster"_ustr)
      .default_value(0.0f)
      .subtype(PROP_FACTOR)
      .min(0.0f)
      .max(1.0f)
      .description("Neutral internal scattering, from none to 0.10 per micrometer. "
                   "Connect Volume to Material Output");
  b.add_input<decl::Float>("Weight"_ustr).available(is_gpu_internal);
}

static void node_shader_buts_filament(ui::Layout &layout, bContext * /*C*/, PointerRNA *ptr)
{
  layout.prop(ptr, "diameter_um", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
}

static void node_shader_init_filament(bNodeTree * /*ntree*/, bNode *node)
{
  /* Keep the geometry driver target separate from the per-shading-point inputs. */
  node->custom3 = 20.0f;
}

}  // namespace nodes::node_shader_bsdf_filament_cc

void register_node_type_sh_bsdf_filament()
{
  namespace file_ns = nodes::node_shader_bsdf_filament_cc;

  static bke::bNodeType ntype;
  sh_node_type_base(&ntype, "ShaderNodeBsdfFilament"_ustr, SH_NODE_BSDF_FILAMENT);
  ntype.ui_name = "Filament BSDF";
  ntype.ui_description = "Dielectric surface, absorption and scattering in a closed filament";
  ntype.enum_name_legacy = "BSDF_FILAMENT";
  ntype.nclass = NODE_CLASS_SHADER;
  ntype.declare = file_ns::node_declare;
  ntype.gather_link_search_ops = search_link_ops_for_shader_bsdf_node;
  ntype.add_ui_poll = object_cycles_shader_nodes_poll;
  ntype.default_width = bke::NodeWidth::_240;
  ntype.draw_buttons = file_ns::node_shader_buts_filament;
  ntype.initfunc = file_ns::node_shader_init_filament;

  bke::node_register_type(ntype);
}

}  // namespace blender
