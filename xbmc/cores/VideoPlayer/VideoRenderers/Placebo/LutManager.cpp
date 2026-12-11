#include "LutManager.h"

#include "ServiceBroker.h"
#include "cores/VideoPlayer/VideoRenderers/ColorManager.h"
#include "filesystem/File.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/Crc32.h"
#include "utils/log.h"

#include <sstream>

using namespace Placebo;

namespace
{
// madvr 3dlut file format support
struct H3DLUT
{
  char signature[4]; // file signature; must be: '3DLT'
  uint32_t fileVersion; // file format version number (currently "1")
  char programName[32]; // name of the program that created the file
  uint64_t programVersion; // version number of the program that created the file
  uint32_t inputBitDepth[3]; // input bit depth per component (Y,Cb,Cr or R,G,B)
  uint32_t inputColorEncoding; // input color encoding standard
  uint32_t outputBitDepth; // output bit depth for all components (valid values are 8, 16 and 32)
  uint32_t outputColorEncoding; // output color encoding standard
  uint32_t parametersFileOffset; // number of bytes between the beginning of the file and array parametersData
  uint32_t parametersSize; // size in bytes of the array parametersData
  uint32_t lutFileOffset; // number of bytes between the beginning of the file and array lutData
  uint32_t lutCompressionMethod; // type of compression used if any (0 = none, ...)
  uint32_t lutCompressedSize; // size in bytes of the array lutData inside the file, whether compressed or not
  uint32_t lutUncompressedSize; // true size in bytes of the array lutData when in memory for usage (outside the file)
  // This header is followed by the char array 'parametersData', of length 'parametersSize',
  // and by the array 'lutDataxx', of length 'lutCompressedSize'.
};
} // namespace

void CLutManager::Init()
{
  Update();
}

bool CLutManager::Load3dLut(const std::string& filename)
{
  struct H3DLUT header;
  XFILE::CFile lutFile;

  if (!lutFile.Open(filename))
  {
    CLog::Log(LOGERROR, "{}: Could not open 3DLUT file: {}", __FUNCTION__, filename);
    return false;
  }

  if (lutFile.Read(&header, sizeof(header)) < static_cast<ssize_t>(sizeof(header)))
  {
    CLog::Log(LOGERROR, "{}: Could not read 3DLUT header: {}", __FUNCTION__, filename);
    return false;
  }

  int rSize = 1 << header.inputBitDepth[0];
  int gSize = 1 << header.inputBitDepth[1];
  int bSize = 1 << header.inputBitDepth[2];

  if (rSize != gSize || rSize != bSize)
  {
    CLog::Log(LOGERROR, "{}: Different channel resolutions unsupported: {}", __FUNCTION__, filename);
    return false;
  }

  if (header.parametersSize > 0)
  {
    std::string paramsData;
    paramsData.resize(header.parametersSize);
    lutFile.Seek(header.parametersFileOffset, SEEK_SET);
    const ssize_t read = lutFile.Read(paramsData.data(), header.parametersSize);
    if (read > 0)
    {
      paramsData.resize(static_cast<size_t>(read));
      ParseParameters(paramsData);
    }
  }

  lutFile.Seek(header.lutFileOffset, SEEK_SET);

  const int components = 3;
  m_lutData.assign(rSize * bSize * gSize * components, 0.0f);
  for (int rIndex = 0; rIndex < rSize; rIndex++)
  {
    for (int gIndex = 0; gIndex < gSize; gIndex++)
    {
      std::vector<uint16_t> input(bSize * 3); // always 3 components
      lutFile.Read(input.data(), input.size() * sizeof(input[0]));
      const int index = (rIndex + gIndex * rSize) * components;
      for (int bIndex = 0; bIndex < bSize; bIndex++)
      {
        const int offset = index + bIndex * rSize * gSize * components;
        m_lutData[offset + 0] = input[bIndex * 3 + 2] / 65535.0f;
        m_lutData[offset + 1] = input[bIndex * 3 + 1] / 65535.0f;
        m_lutData[offset + 2] = input[bIndex * 3 + 0] / 65535.0f;
      }
    }
  }

  m_lut = {};
  m_lut.signature = Crc32::Compute(filename);
  m_lut.data = m_lutData.data();
  m_lut.size[0] = rSize;
  m_lut.size[1] = gSize;
  m_lut.size[2] = bSize;

  m_bIsLoaded = true;
  m_lutPath = filename;
  lutFile.Close();
  CLog::Log(LOGINFO, "{}: Loaded 3DLUT: {}", __FUNCTION__, filename);
  return true;
}

void CLutManager::Update()
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const bool enabled = settings->GetBool("videoscreen.cmsenabled") &&
                       settings->GetInt("videoscreen.cmsmode") == CMS_MODE_3DLUT;
  const std::string filename = enabled ? settings->GetString("videoscreen.cms3dlut") : "";

  if (!enabled || filename.empty())
  {
    if (m_bIsLoaded || !m_lutPath.empty())
    {
      Close();
    }
    return;
  }

  if (m_bIsLoaded && filename == m_lutPath)
    return;

  Close();
  if (!Load3dLut(filename))
    Close();
}

void CLutManager::Close()
{
  m_bIsLoaded = false;
  m_lut = {};
  m_lutData.clear();
  m_lutPath.clear();
  m_inputPrimaries = {};
}

void CLutManager::ParseParameters(const std::string& paramsData)
{
  std::istringstream stream(paramsData);
  std::string line;
  while (std::getline(stream, line))
  {
    if (line.rfind("Input_Primaries", 0) != 0)
      continue;

    std::istringstream values(line.substr(std::string("Input_Primaries").size()));
    float v[8] = {};
    bool ok = true;
    for (float& f : v)
    {
      if (!(values >> f))
      {
        ok = false;
        break;
      }
    }
    if (!ok)
    {
      CLog::Log(LOGWARNING, "{}: 3DLUT has malformed Input_Primaries", __FUNCTION__);
      return;
    }

    pl_raw_primaries measured = 
    {
      {v[0], v[1]},
      {v[2], v[3]},
      {v[4], v[5]},
      {v[6], v[7]}
    };


    for (int prim = 1; prim < PL_COLOR_PRIM_COUNT; prim++)
    {
      const pl_raw_primaries* raw = pl_raw_primaries_get(static_cast<pl_color_primaries>(prim));
      if (pl_raw_primaries_similar(raw, &measured))
      {
        m_inputPrimaries = static_cast<pl_color_primaries>(prim);
        break;
      }
    }
    if (!m_inputPrimaries)
    {
      m_inputPrimaries = PL_COLOR_PRIM_BT_709;
      CLog::Log(LOGWARNING, "{}: Non standard container. Setting to default", __FUNCTION__);
    }

    CLog::Log(LOGINFO, "{}: 3DLUT Input_Primaries: {}", __FUNCTION__, pl_color_primaries_name(m_inputPrimaries));
    return;
  }

  CLog::Log(LOGDEBUG, "{}: 3DLUT has no Input_Primaries metadata", __FUNCTION__);
}