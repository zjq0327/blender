/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <string>

namespace blender {
struct Curves;
struct Material;
struct Mesh;

namespace nodes::filament {

/** Read the optional material override. Keep the caller's diameter for a null material. */
bool read_material_diameter(Material *material, float &diameter_um);

/** Uses native Curves attributes and material slots only. Caller owns the resulting mesh. */
Mesh *sweep(const Curves &curves, int sides, std::string &error);

}  // namespace nodes::filament
}  // namespace blender
