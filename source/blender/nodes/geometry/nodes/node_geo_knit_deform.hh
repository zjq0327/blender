/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

#include "BLI_math_vector.hh"

namespace blender::nodes::knit_deform {

/* Coordinates are lengths in the unrolled material frame. The mask is sampled
 * in material UV, never in the new (possibly wrapped) binding coordinates. */
struct Target {
  double2 axis2;
  double fraction;

  explicit Target(const float3 rgb)
  {
    const double2 a = 2.0 * double2(rgb.y, rgb.z) - double2(1);
    const double l2 = math::length_squared(a);
    axis2 = l2 > 1e-10 && std::isfinite(l2) ? a / std::sqrt(l2) : double2(1, 0);
    fraction = std::isfinite(rgb.x) ? std::clamp(double(rgb.x), 0.0, 1.0) : 1.0;
  }

  /* Columns of s*d*d^T. The double-angle representation has no sign ambiguity. */
  double2 column(const int i) const
  {
    return 0.5 * fraction * (i == 0 ? double2(1.0 + axis2.x, axis2.y) :
                                      double2(axis2.y, 1.0 - axis2.x));
  }
};

struct Frame {
  double2 u;
  double2 v;

  double determinant() const
  {
    return u.x * v.y - u.y * v.x;
  }

  double stretch(const double2 axis2) const
  {
    const double a = math::length_squared(u);
    const double b = math::length_squared(v);
    const double squared = 0.5 * (a + b + axis2.x * (a - b)) + axis2.y * math::dot(u, v);
    return std::sqrt(std::max(0.0, squared)) - 1.0;
  }

  double2 principal_axis() const
  {
    const double2 t(math::length_squared(u) - math::length_squared(v), 2.0 * math::dot(u, v));
    return math::length_squared(t) < 1e-16 ? double2(1, 0) : math::normalize(t);
  }
};

/* One shared displacement per lattice vertex. Adjacent stitches and adjacent courses
 * use the same field. On a cylinder the last U column aliases the first. */
class Sheet {
  struct Edge {
    int a, b;
    double weight;
  };
  using Field = std::vector<double2>;

  /* Bilinear cell gradient evaluated at its center. A scalar directional
   * constraint reads d^T (grad displacement) d from all four corners.
   * Reversing d leaves this projection invariant. */
  struct Axial {
    int corner[4];
    double2 coeff[4];
    double weight;

    void add(Field &out, const double value) const
    {
      for (int i = 0; i < 4; i++) {
        out[corner[i]] += coeff[i] * (value * weight);
      }
    }

    double eval(const Field &x) const
    {
      double v = 0;
      for (int i = 0; i < 4; i++) {
        v += math::dot(x[corner[i]], coeff[i]);
      }
      return v;
    }
  };
  std::vector<Axial> axial_;
  const int nx_, ny_, stride_;
  const bool periodic_, free_;
  const double2 size_, step_;
  const double stretch_;
  std::vector<Edge> edges_;
  Field solution_;
  double correction_scale_ = 1.0;
  std::vector<double> shape_;

  int index(const int x, const int y) const
  {
    return y * stride_ + ((periodic_ && x == nx_) ? 0 : x);
  }

  /* Fixed dimensions pin only the outward component. Sliding along a boundary
   * is allowed. A free patch has a translation null space with zero-mean RHS. */
  void constrain(Field &a) const
  {
    if (free_) {
      return;
    }
    for (int i = 0; i < stride_; i++) {
      a[index(i, 0)].y = a[index(i, ny_)].y = 0;
    }
    if (!periodic_) {
      for (int j = 0; j <= ny_; j++) {
        a[index(0, j)].x = a[index(nx_, j)].x = 0;
      }
    }
  }

  void multiply(const Field &x, Field &y) const
  {
    /* Weak locality penalty on a fitted shell. Do not bias an affine free test. */
    const double anchor = free_ ? 0.0 : 0.0125;
    for (size_t i = 0; i < y.size(); i++) {
      y[i] = x[i] * anchor;
    }
    for (const Edge &e : edges_) {
      const double2 d = (x[e.b] - x[e.a]) * e.weight;
      y[e.b] += d;
      y[e.a] -= d;
    }
    for (const Axial &term : axial_) {
      term.add(y, term.eval(x));
    }
    constrain(y);
  }

  static double dot(const Field &a, const Field &b)
  {
    double sum = 0;
    for (size_t k = 0; k < a.size(); k++) {
      sum += math::dot(a[k], b[k]);
    }
    return sum;
  }

  /* Linear extrapolation at free edges reproduces an affine map all the way
   * to the first and last needle. Periodic ghosts preserve the seam tangent. */
  double3 value(const int x, const int y) const
  {
    if (y < 0 || y > ny_) {
      const int b = y < 0 ? 0 : ny_;
      return 2.0 * value(x, b) - value(x, 2 * b - y);
    }
    if (!periodic_ && (x < 0 || x > nx_)) {
      const int b = x < 0 ? 0 : nx_;
      return 2.0 * value(b, y) - value(2 * b - x, y);
    }
    const int i = index(periodic_ ? (x + nx_) % nx_ : x, y);
    return double3(solution_[i].x, solution_[i].y, shape_[i]);
  }

  /* Fair the displacement, not the yarn itself. An abrupt turn in a stroke
   * must not become an arbitrarily tight bend in the seven helical wraps.
   * The separable binomial kernel preserves affine fields, periodicity and
   * the pinned edge components. Only large gradients need extra passes. */
  void fair()
  {
    Field next(solution_.size());
    std::vector<double> profile(shape_.size());
    for (int pass = 0; pass < 8; pass++) {
      double peak = 0.0;
      for (int dim = 0; dim < 2; dim++) {
        const int dx = int(dim == 0);
        const int dy = int(dim == 1);
        for (int y = 0; y <= ny_; y++) {
          for (int x = 0; x < stride_; x++) {
            const int i = index(x, y);
            const double3 a = value(x - dx, y - dy);
            const double3 b = value(x, y);
            const double3 c = value(x + dx, y + dy);
            const double3 q = 0.25 * (a + 2.0 * b + c);
            next[i] = double2(q.x, q.y);
            profile[i] = q.z;
            const double2 delta(c.x - b.x, c.y - b.y);
            peak = std::max(peak, math::length_squared(delta) / (step_[dim] * step_[dim]));
          }
        }
        solution_.swap(next);
        shape_.swap(profile);
      }
      if (pass >= 2 && peak < 0.35 * 0.35) {
        break;
      }
    }
  }

  /* A constrained vertical stroke can force the unpainted end courses into
   * a narrow strip. Backtrack on the shared solution (including the lobe
   * correction) rather than clipping individual positions or filament radii.
   * The smallest eigenvalue of sym(grad u) bounds projected contraction in
   * every direction relative to the fitted shell. This guard does not replace
   * the exact downstream contact and bend checks. */
  void limit_compression(const double2 fit)
  {
    double peak = 0;
    for (int y = 0; y <= 2 * ny_; y++) {
      for (int x = 0; x <= 2 * nx_; x++) {
        const Frame f = frame(double2(0.5 * x / nx_, 0.5 * y / ny_), fit);
        const double a = f.u.x / fit.x - 1.0;
        const double b = f.v.y / fit.y - 1.0;
        const double shear = f.u.y / fit.x + f.v.x / fit.y;
        const double low = 0.5 * (a + b - std::hypot(a - b, shear));
        peak = std::max(peak, -low);
      }
    }
    constexpr double max_compression = 0.20;
    if (peak > max_compression) {
      correction_scale_ = max_compression / peak;
      for (size_t i = 0; i < solution_.size(); i++) {
        solution_[i] *= correction_scale_;
        shape_[i] = 1.0 + (shape_[i] - 1.0) * correction_scale_;
      }
    }
  }

  static double3 cubic(const double3 a, const double3 b, const double3 c, const double3 d,
                       const double t)
  {
    /* Uniform cubic B-spline. C2 across every cell and periodic at U=0, so
     * a brush edge cannot introduce a curvature jump in the swept wraps.
     * Linear ghost values reproduce affine maps even at a free edge. */
    const double s = 1.0 - t;
    return (a * (s * s * s) + b * (4.0 - 6.0 * t * t + 3.0 * t * t * t) +
            c * (4.0 - 6.0 * s * s + 3.0 * s * s * s) + d * (t * t * t)) /
           6.0;
  }

 public:
  Sheet(const int columns, const int rows, const double2 size, const double stretch,
        const bool periodic, const bool free_sheet)
      : nx_(std::clamp(6 * columns, 6, 128)),
        ny_(std::clamp(6 * rows + 3, 6, 128)),
        stride_(nx_ + (periodic ? 0 : 1)),
        periodic_(periodic),
        free_(free_sheet),
        size_(size),
        step_(size.x / nx_, size.y / ny_),
        stretch_(stretch),
        solution_(stride_ * (ny_ + 1), double2(0)),
        shape_(solution_.size(), 0.0)
  {
  }

  /* Minimize the sum of squared edge-vector errors. For a fitted sheet the
   * fitted baseline is already present: solve for its correction, not a second
   * multiplication by the absolute target. Sample quadrature before CG so that
   * the image is never touched in the inner iterations. */
  template<typename Sample> bool solve(const double2 fit, const Sample &sample)
  {
    Field residual(solution_.size(), double2(0));
    for (int y = 0; y <= ny_; y++) {
      for (int x = 0; x < stride_; x++) {
        const int a = index(x, y);
        shape_[a] = Target(sample(float2(float(x) / nx_, float(y) / ny_))).column(0).x;
        if (!free_ && x < nx_ && y < ny_) {
          const Target center(sample(float2((x + 0.5f) / nx_, (y + 0.5f) / ny_)));
          const double theta = 0.5 * std::atan2(center.axis2.y, center.axis2.x);
          const double2 d(std::cos(theta), std::sin(theta));
          const double gx = 0.5 * d.x / step_.x;
          const double gy = 0.5 * d.y / step_.y;
          /* Retain a background penalty to keep the circumference correction from
           * accumulating in a single narrow band beside a brush stroke. */
          const double priority = 1.0 - center.column(0).x;
          const Axial term{{a, index(x + 1, y), index(x, y + 1), index(x + 1, y + 1)},
                           {d * (-gx - gy), d * (gx - gy), d * (-gx + gy), d * (gx + gy)},
                           (6.0 + 18.0 * priority) * step_.x * step_.y};
          axial_.push_back(term);
          term.add(residual, 1.0 + stretch_ * center.fraction - math::dot(d, fit * d));
        }
        for (int k = 0; k < 2; k++) {
          if ((k == 0 && x == nx_) || (k == 1 && y == ny_)) {
            continue;
          }
          const int b = index(x + (k == 0), y + (k == 1));
          double2 strain(0);
          for (const double t : {0.25, 0.75}) {
            const float2 uv(float((x + (k == 0 ? t : 0.0)) / nx_),
                            float((y + (k == 1 ? t : 0.0)) / ny_));
            const Target target(sample(uv));
            double2 change = target.column(k) * stretch_;
            if (!free_) {
              /* Share the correction between the full target matrix and the
               * fitted reference. The axial term above controls the painted length. */
              if (k == 0) {
                change.x -= stretch_;
              }
              else {
                change.y += (1.0 - fit.y) * (1.0 - target.column(0).x);
              }
              change *= 0.5;
            }
            strain += 0.5 * change;
          }
          /* In the unpainted part, protect the reference row spacing as
           * well as the course direction when closing a fitted cylinder. */
          const double row_weight = (!free_ && k == 1) ? 1.0 + 2.0 * shape_[a] : 1.0;
          const double weight = row_weight * step_[1 - k] / step_[k];
          const double2 d = strain * (weight * step_[k]);
          edges_.push_back({a, b, weight});
          residual[b] += d;
          residual[a] -= d;
        }
      }
    }
    constrain(residual);
    Field p = residual;
    Field ap(p.size());
    double rr = dot(residual, residual);
    const double eps = std::max(rr * 1e-18, math::length_squared(size_) * 1e-26);
    for (int it = 0; it < 2048 && rr > eps; it++) {
      multiply(p, ap);
      const double denom = dot(p, ap);
      if (!(denom > 0)) {
        return false;
      }
      const double alpha = rr / denom;
      for (size_t i = 0; i < p.size(); i++) {
        solution_[i] += alpha * p[i];
        residual[i] -= alpha * ap[i];
      }
      const double next = dot(residual, residual);
      for (size_t i = 0; i < p.size(); i++) {
        p[i] = residual[i] + (next / rr) * p[i];
      }
      rr = next;
    }
    if (!(rr <= eps)) {
      return false;
    }
    fair();
    if (!free_) {
      limit_compression(fit);
    }
    return true;
  }

  /* Match |F d| at the guide samples, including sub-cell strokes. The linear
   * solve above instead used d^T F d at cell centers, before fairing. Keep its
   * smooth solution as the reference and optimize only the shared displacement.
   * Derivatives here are those of the same cubic used by at(), in sheet units. */
  void refine(const double2 fit, const Span<float3> samples, const Span<float2> rest_uv)
  {
    struct Stencil {
      int start_x, start_y;
      double coeff[16];
      double2 base;
      double length;
    };
    const auto basis = [](const double t, double b[4], double g[4]) {
      const double s = 1.0 - t;
      b[0] = s * s * s / 6.0;
      b[1] = (4.0 - 6.0 * t * t + 3.0 * t * t * t) / 6.0;
      b[2] = (4.0 - 6.0 * s * s + 3.0 * s * s * s) / 6.0;
      b[3] = t * t * t / 6.0;
      g[0] = -0.5 * s * s;
      g[1] = -2.0 * t + 1.5 * t * t;
      g[2] = 2.0 * s - 1.5 * s * s;
      g[3] = 0.5 * t * t;
    };
    /* Fold the extrapolated ghost coefficients into their two real samples. */
    const auto fold = [](const int n, int &i, double c[4]) {
      if (i < 0) {
        c[1] += 2.0 * c[0];
        c[2] -= c[0];
        for (int k = 0; k < 3; k++) {
          c[k] = c[k + 1];
        }
        c[3] = 0.0;
        i++;
      }
      if (i + 3 > n) {
        c[2] += 2.0 * c[3];
        c[1] -= c[3];
        for (int k = 3; k > 0; k--) {
          c[k] = c[k - 1];
        }
        c[0] = 0.0;
        i--;
      }
    };
    std::vector<Stencil> terms;
    terms.reserve(samples.size());
    std::vector<double> diagonal(solution_.size(), 0.0);
    const auto visit = [&](const Stencil &t, auto fn) {
      for (int j = 0; j < 4; j++) {
        for (int i = 0; i < 4; i++) {
          int x = t.start_x + i;
          if (periodic_) {
            x = (x + nx_) % nx_;
          }
          fn(index(x, t.start_y + j), t.coeff[4 * j + i]);
        }
      }
    };
    for (const int i : samples.index_range()) {
      const double2 uv(rest_uv[i]);
      if (!(uv.x >= 0 && uv.x <= 1 && uv.y >= 0 && uv.y <= 1)) {
        return; /* Report invalid coordinates in the caller. */
      }
      const Target target(samples[i]);
      const double angle = 0.5 * std::atan2(target.axis2.y, target.axis2.x);
      const double2 d(std::cos(angle), std::sin(angle));
      const double2 p = uv * double2(nx_, ny_);
      const int x = std::min(nx_ - 1, int(p.x)), y = std::min(ny_ - 1, int(p.y));
      double u[4], v[4], du[4], dv[4];
      basis(p.x - x, u, du);
      basis(p.y - y, v, dv);
      Stencil &t = terms.emplace_back();
      t.start_x = x - 1;
      t.start_y = y - 1;
      if (!periodic_) {
        int k = t.start_x;
        fold(nx_, k, u);
        fold(nx_, t.start_x, du);
      }
      int k = t.start_y;
      fold(ny_, k, v);
      fold(ny_, t.start_y, dv);
      t.base = d * fit;
      t.length = 1.0 + stretch_ * target.fraction;
      double norm = 0.0;
      for (int b = 0; b < 4; b++) {
        for (int a = 0; a < 4; a++) {
          const double c = du[a] * v[b] * d.x / step_.x + u[a] * dv[b] * d.y / step_.y;
          t.coeff[b * 4 + a] = c;
          norm += std::abs(c);
        }
      }
      visit(t, [&](int id, double c) { diagonal[id] += norm * std::abs(c); });
    }
    const double floor = 0.05 * *std::max_element(diagonal.begin(), diagonal.end());
    if (!(floor > 0.0)) {
      return;
    }
    const Field initial = solution_;
    Field grad(solution_.size());
    for (int pass = 0; pass < 30; pass++) {
      std::fill(grad.begin(), grad.end(), double2(0));
      for (const Stencil &t : terms) {
        double2 tangent = t.base;
        visit(t, [&](int id, double c) { tangent += c * solution_[id]; });
        const double len = math::length(tangent);
        const double2 r = tangent * (t.length / std::max(len, 1e-12) - 1.0);
        visit(t, [&](int id, double c) { grad[id] += c * r; });
      }
      constrain(grad);
      for (size_t k = 0; k < solution_.size(); k++) {
        solution_[k] += 1.5 * grad[k] / std::max(diagonal[k], floor) +
                        0.015 * (initial[k] - solution_[k]);
      }
    }
    if (periodic_) {
      /* A closed course cannot change its circumference. When only half of
       * it is painted the residual cannot be removed at every sample. Bound
       * the additional displacement gradient in the seam and interior alike,
       * preserving the shared C2 field and the original linear solution. */
      double peak = 0.0;
      for (int y = 0; y <= ny_; y++) {
        for (int x = 0; x < nx_; x++) {
          const int a = index(x, y);
          const double2 delta = solution_[a] - initial[a];
          for (int k = 0; k < 2; k++) {
            if (k == 1 && y == ny_) {
              continue;
            }
            const int b = index(x + (k == 0), y + (k == 1));
            peak = std::max(peak, math::length(solution_[b] - initial[b] - delta) / step_[k]);
          }
        }
      }
      constexpr double max_gradient_change = 0.025;
      if (peak > max_gradient_change) {
        const double scale = max_gradient_change / peak;
        for (size_t k = 0; k < solution_.size(); k++) {
          solution_[k] = initial[k] + scale * (solution_[k] - initial[k]);
        }
      }
    }
    const double previous = correction_scale_;
    correction_scale_ = 1.0;
    limit_compression(fit);
    correction_scale_ *= previous;
  }

  double correction_scale() const
  {
    return correction_scale_;
  }

  double3 at(const double2 uv) const
  {
    const double2 grid = uv * double2(nx_, ny_);
    const int x = std::clamp(int(std::floor(grid.x)), 0, nx_ - 1);
    const int y = std::clamp(int(std::floor(grid.y)), 0, ny_ - 1);
    double3 r[4];
    for (int i = 0; i < 4; i++) {
      const int j = y + i - 1;
      r[i] = cubic(value(x - 1, j), value(x, j), value(x + 1, j), value(x + 2, j), grid.x - x);
    }
    return cubic(r[0], r[1], r[2], r[3], grid.y - y);
  }

  Frame frame(const double2 uv, const double2 fit) const
  {
    constexpr double h = 1.e-5;
    const double3 x = at(uv + double2(h, 0)) - at(uv - double2(h, 0));
    const double3 y = at(uv + double2(0, h)) - at(uv - double2(0, h));
    return {double2(fit.x, 0) + double2(x.x, x.y) / (2.0 * h * size_.x),
            double2(0, fit.y) + double2(y.x, y.y) / (2.0 * h * size_.y)};
  }
};

}  // namespace blender::nodes::knit_deform
