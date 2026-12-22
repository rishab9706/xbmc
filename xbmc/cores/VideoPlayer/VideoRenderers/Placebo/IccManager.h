/*
 *  Copyright (C) 2005-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <libplacebo/shaders/icc.h>

namespace Placebo
{
class CIccManager
{
public:
  CIccManager() = default;
  ~CIccManager() { Close(); }

  void Init(pl_log log, pl_cache cache = nullptr); // Log obj should be managed externally
  void Update(pl_log log);
  void Close();
  void SetCache(pl_cache cache);

  pl_icc_object m_icc = nullptr;

private:
  void Load(pl_log log, bool useVcgt);

  pl_icc_profile m_iccProfile = {};
  pl_icc_params m_iccParams = pl_icc_default_params;
  std::vector<uint8_t> m_iccData;
  std::string m_iccPath;
  int m_iccLutSize = 0;
  pl_cache m_cache = nullptr;
};
} // namespace