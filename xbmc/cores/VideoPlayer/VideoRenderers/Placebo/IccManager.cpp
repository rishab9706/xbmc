#include "IccManager.h"
#include "settings/SettingsComponent.h"
#include "settings/Settings.h"
#include "ServiceBroker.h"
#include "filesystem/File.h"
#include "utils/log.h"
#include "cores/VideoPlayer/VideoRenderers/ColorManager.h"

using namespace Placebo;

void CIccManager::Init(pl_log log, pl_cache cache)
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  if (!settings->GetBool("videoscreen.cmsenabled"))
    return;
  if (settings->GetInt("videoscreen.cmsmode") != CMS_MODE_PROFILE)
    return;

  Close();

  m_iccPath = settings->GetString("videoscreen.displayprofile");
  if (m_iccPath.empty())
    return;

  std::vector<uint8_t> iccData = {};
  XFILE::CFile iccFile = {};
  iccFile.LoadFile(m_iccPath, iccData);
  if (iccData.empty())
  {
    CLog::Log(LOGWARNING, "Failed to read ICC profile: {}", m_iccPath);
    return;
  }

  m_iccProfile = 
  {
    .data = iccData.data(),
    .len = iccData.size(),
    .signature = 0
  };
  pl_icc_profile_compute_signature(&m_iccProfile);

  m_iccLutSize = 1 << settings->GetInt("videoscreen.cmslutsize");
  m_iccParams.size_r = m_iccParams.size_g = m_iccParams.size_b = m_iccLutSize;
  m_iccParams.use_vcgt = true;
  m_iccParams.vcgt_size = 256;
  m_iccParams.intent = PL_INTENT_RELATIVE_COLORIMETRIC;
  m_iccParams.cache = cache;

  if (!pl_icc_update(log, &m_icc, &m_iccProfile, &m_iccParams))
  {
    CLog::Log(LOGWARNING, "Failed to open ICC Profile");
    Close();
  }
}

void CIccManager::Close()
{
  if (m_icc)
    pl_icc_close(&m_icc);

  m_iccLutSize = 0;
  m_iccParams = {};
  m_iccPath.clear();
  m_iccProfile = {};
}

void CIccManager::Update(pl_log log)
{
  if (!m_icc)
    return;

  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  m_iccLutSize = 1 << settings->GetInt("videoscreen.cmslutsize");
  m_iccParams.size_r = m_iccParams.size_g = m_iccParams.size_b = m_iccLutSize;

  if (!pl_icc_update(log, &m_icc, &m_iccProfile, &m_iccParams))
  {
    CLog::Log(LOGWARNING, "Failed to update Profile");
    Close();
  }
}

void CIccManager::SetCache(pl_cache cache)
{
  if (!m_icc)
    return;
  m_iccParams.cache = cache;
}