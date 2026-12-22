#include "IccManager.h"

#include "ServiceBroker.h"
#include "cores/VideoPlayer/VideoRenderers/ColorManager.h"
#include "filesystem/File.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/log.h"

using namespace Placebo;

void CIccManager::Init(pl_log log, pl_cache cache)
{
  m_cache = cache;
  Update(log);
}

void CIccManager::Load(pl_log log, bool useVcgt)
{
  XFILE::CFile iccFile;
  m_iccData.clear();
  if (!iccFile.LoadFile(m_iccPath, m_iccData) || m_iccData.empty())
  {
    CLog::Log(LOGWARNING, "Failed to read ICC profile: {}", m_iccPath);
    return;
  }

  m_iccProfile = {
      .data = m_iccData.data(),
      .len = m_iccData.size(),
      .signature = 0,
  };
  pl_icc_profile_compute_signature(&m_iccProfile);

  m_iccParams = pl_icc_default_params;
  m_iccParams.size_r = m_iccParams.size_g = m_iccParams.size_b = m_iccLutSize;
  m_iccParams.use_vcgt = useVcgt;
  m_iccParams.vcgt_size = 256;
  m_iccParams.intent = PL_INTENT_RELATIVE_COLORIMETRIC;
  m_iccParams.max_luma = 0.0f;
  m_iccParams.cache = m_cache;

  if (!pl_icc_update(log, &m_icc, &m_iccProfile, &m_iccParams))
  {
    CLog::Log(LOGWARNING, "Failed to open ICC profile: {}", m_iccPath);
    Close();
    return;
  }

  CLog::Log(LOGINFO, "Loaded ICC profile: {}", m_iccPath);
}

void CIccManager::Close()
{
  if (m_icc)
    pl_icc_close(&m_icc);

  m_iccLutSize = 0;
  m_iccParams = pl_icc_default_params;
  m_iccPath.clear();
  m_iccProfile = {};
  m_iccData.clear();
}

void CIccManager::Update(pl_log log)
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const bool enabled = settings->GetBool("videoscreen.cmsenabled") &&
                       settings->GetInt("videoscreen.cmsmode") == CMS_MODE_PROFILE;
  const std::string path =
      enabled ? settings->GetString(CSettings::SETTING_VIDEOSCREEN_DISPLAYPROFILE) : "";
  const int lutSize = 1 << settings->GetInt("videoscreen.cmslutsize");
  const bool useVcgt = settings->GetBool("videoscreen.cmsvcgt");

  if (!enabled || path.empty())
  {
    Close();
    return;
  }

  const bool pathChanged = (path != m_iccPath);
  const bool sizeChanged = (lutSize != m_iccLutSize);
  const bool vcgtChanged = (useVcgt != m_iccParams.use_vcgt);

  if (!m_icc || pathChanged)
  {
    m_iccPath = path;
    m_iccLutSize = lutSize;

    Load(log, useVcgt);

    return;
  }

  if (!sizeChanged && !vcgtChanged)
    return;

  m_iccLutSize = lutSize;
  m_iccParams.size_r = m_iccParams.size_g = m_iccParams.size_b = m_iccLutSize;
  m_iccParams.use_vcgt = useVcgt;
  m_iccParams.cache = m_cache;

  if (!pl_icc_update(log, &m_icc, &m_iccProfile, &m_iccParams))
  {
    CLog::Log(LOGWARNING, "Failed to update ICC profile: {}", m_iccPath);
    Close();
    return;
  }

  return;
}

void CIccManager::SetCache(pl_cache cache)
{
  m_cache = cache;
  if (m_icc)
    m_iccParams.cache = cache;
}