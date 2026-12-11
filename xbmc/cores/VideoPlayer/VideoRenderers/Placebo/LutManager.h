/*
 *  Copyright (C) 2005-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <libplacebo/colorspace.h>
#include <libplacebo/shaders/lut.h>

namespace Placebo
{
class CLutManager
{
public:
  CLutManager() = default;
  ~CLutManager() { Close(); }

  void Init();
  void Update();
  void Close();
  bool IsLoaded() const { return m_bIsLoaded; }
  pl_custom_lut* GetLutObj() { return m_bIsLoaded ? &m_lut : nullptr; }

  pl_color_primaries GetInputPrimaries() const { return m_inputPrimaries; }

private:
  bool Load3dLut(const std::string& filename);
  void ParseParameters(const std::string& paramsData);

  pl_custom_lut m_lut = {};
  std::vector<float> m_lutData;
  std::string m_lutPath;
  pl_color_primaries m_inputPrimaries = PL_COLOR_PRIM_UNKNOWN;
  bool m_bIsLoaded = false;
};
} // namespace Placebo