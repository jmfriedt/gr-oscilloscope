/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   Siglent (ver.E02) backend declaration (VXI-11 / SCPI).
 */

#include "oscilloscope_impl.h"

namespace gr {
namespace oscilloscope {

class scope_backend_siglent_e02 : public scope_backend
{
public:
  explicit scope_backend_siglent_e02(oscilloscope_impl* owner) : _o(owner) {}
  ~scope_backend_siglent_e02() override = default;

  bool init() override;
  void shutdown() override;

  bool apply_range(float) override;
  bool apply_rate(float) override;
  bool apply_duration(float) override;
  bool acquire() override;

private:
  oscilloscope_impl* _o;
};

} // namespace oscilloscope
} // namespace gr
