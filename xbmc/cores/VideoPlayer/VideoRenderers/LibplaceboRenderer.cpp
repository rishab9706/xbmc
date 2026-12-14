#include "LibplaceboRenderer.h"

#include "FileItemList.h"
#include "RenderFactory.h"
#include "ServiceBroker.h"
#include "cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodec.h"
#include "cores/VideoPlayer/VideoRenderers/RenderFlags.h"
#include "filesystem/Directory.h"
#include "filesystem/File.h"
#include "filesystem/SpecialProtocol.h"
#include "rendering/GLExtensions.h"
#include "rendering/MatrixGL.h"
#include "rendering/gl/RenderSystemGL.h"
#include "utils/GLUtils.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/log.h"
#include "utils/EGLUtils.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"
#include "settings/SettingsComponent.h"
#include "settings/Settings.h"
#include "ColorManager.h"
#include "VideoRenderers/VideoShaders/ConversionMatrix.h"

#include <algorithm>
#include <cmath>
#include <vector>

#define PBO_OFFSET 16

#ifdef TARGET_DARWIN_OSX
#include "platform/darwin/osx/CocoaInterface.h"
#endif

#if defined(TARGET_DARWIN_OSX)
#include <CoreVideo/CoreVideo.h>
#include <OpenGL/CGLIOSurface.h>
#endif

extern "C" {
  #include <libplacebo/utils/libav.h>
}

namespace
{
constexpr int64_t SHADER_CACHE_LIMIT = 16 << 20;
/* The gamut-mapping 3DLUT alone is about 3 MB. */
constexpr int64_t SHADER_CACHE_OBJECT_LIMIT = 8 << 20;
/* Large enough for the biggest 3DLUT Kodi allows (256^3, 16-bit). */
constexpr int64_t ICC_CACHE_LIMIT = 128 << 20;

pl_voidfunc_t GetProcAddress(void* priv, const char* procname)
{
  return CEGLUtils::GetRequiredProcAddress<pl_voidfunc_t>(procname);
}

/* libplacebo never removes stale cache files, so enforce the size limit here by
 * deleting the least recently written entries. */
void PruneCacheDirectory(const std::string& dir, int64_t maxSize)
{
  CFileItemList items;
  if (!XFILE::CDirectory::GetDirectory(dir, items, "", XFILE::DIR_FLAG_NO_FILE_DIRS))
    return;

  struct CacheFile
  {
    std::string path;
    int64_t size;
    int64_t mtime;
  };

  std::vector<CacheFile> files;
  int64_t totalSize = 0;
  for (const auto& item : items)
  {
    if (item->IsFolder())
      continue;

    files.push_back({item->GetPath(), item->GetSize(),
                     item->GetProperty(XFILE::DIR_PROPERTY_STAT_MTIME).asInteger(0)});
    totalSize += item->GetSize();
  }

  if (totalSize <= maxSize)
    return;

  std::sort(files.begin(), files.end(),
            [](const CacheFile& a, const CacheFile& b) { return a.mtime < b.mtime; });

  for (const auto& file : files)
  {
    if (totalSize <= maxSize)
      break;

    if (XFILE::CFile::Delete(file.path))
      totalSize -= file.size;
  }
}

/* libplacebo leaves the GL context in its own state (unbound VAO, framebuffer 0,
 * disabled scissor/blend, custom viewport), which breaks Kodi's subsequent GUI
 * and OSD drawing. Save and restore everything Kodi relies on. */
class CGLStateGuard
{
public:
  CGLStateGuard()
  {
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &m_drawFbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &m_readFbo);
    glGetIntegerv(GL_VIEWPORT, m_viewport);
    glGetIntegerv(GL_SCISSOR_BOX, m_scissorBox);
    glGetIntegerv(GL_CURRENT_PROGRAM, &m_program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &m_vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &m_activeTexture);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &m_arrayBuffer);
    glGetIntegerv(GL_BLEND_SRC_RGB, &m_blendSrcRgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &m_blendDstRgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &m_blendSrcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &m_blendDstAlpha);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &m_blendEquationRgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &m_blendEquationAlpha);
    m_blend = glIsEnabled(GL_BLEND);
    m_scissorTest = glIsEnabled(GL_SCISSOR_TEST);
    m_depthTest = glIsEnabled(GL_DEPTH_TEST);
    m_cullFace = glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &m_texture2D);
  }

  ~CGLStateGuard() { Restore(); }

  CGLStateGuard(const CGLStateGuard&) = delete;
  CGLStateGuard& operator=(const CGLStateGuard&) = delete;

  void Restore()
  {
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_drawFbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_readFbo);
    glViewport(m_viewport[0], m_viewport[1], m_viewport[2], m_viewport[3]);
    glScissor(m_scissorBox[0], m_scissorBox[1], m_scissorBox[2], m_scissorBox[3]);
    if (m_scissorTest)
      glEnable(GL_SCISSOR_TEST);
    else
      glDisable(GL_SCISSOR_TEST);
    if (m_depthTest)
      glEnable(GL_DEPTH_TEST);
    else
      glDisable(GL_DEPTH_TEST);
    if (m_cullFace)
      glEnable(GL_CULL_FACE);
    else
      glDisable(GL_CULL_FACE);
    glBlendFuncSeparate(m_blendSrcRgb, m_blendDstRgb, m_blendSrcAlpha, m_blendDstAlpha);
    glBlendEquationSeparate(m_blendEquationRgb, m_blendEquationAlpha);
    if (m_blend)
      glEnable(GL_BLEND);
    else
      glDisable(GL_BLEND);
    glUseProgram(m_program);
    glBindVertexArray(m_vao);
    glActiveTexture(m_activeTexture);
    glBindTexture(GL_TEXTURE_2D, m_texture2D);
    glBindBuffer(GL_ARRAY_BUFFER, m_arrayBuffer);
  }

private:
  GLint m_drawFbo = 0;
  GLint m_readFbo = 0;
  GLint m_viewport[4] = {};
  GLint m_scissorBox[4] = {};
  GLint m_program = 0;
  GLint m_vao = 0;
  GLint m_activeTexture = GL_TEXTURE0;
  GLint m_arrayBuffer = 0;
  GLint m_blendSrcRgb = GL_ONE;
  GLint m_blendDstRgb = GL_ZERO;
  GLint m_blendSrcAlpha = GL_ONE;
  GLint m_blendDstAlpha = GL_ZERO;
  GLint m_blendEquationRgb = GL_FUNC_ADD;
  GLint m_blendEquationAlpha = GL_FUNC_ADD;
  GLint m_texture2D = 0;
  GLboolean m_blend = GL_FALSE;
  GLboolean m_scissorTest = GL_FALSE;
  GLboolean m_depthTest = GL_FALSE;
  GLboolean m_cullFace = GL_FALSE;
};
} // namespace

CPlaceboRendererGL::CPictureBuffer::CPictureBuffer()
{
  memset(&fields, 0, sizeof(fields));
  memset(&image , 0, sizeof(image));
  memset(&pbo   , 0, sizeof(pbo));
  videoBuffer = nullptr;
  loaded = false;
}

CBaseRenderer* CPlaceboRendererGL::Create(CVideoBuffer *buffer)
{
  return new CPlaceboRendererGL();
}

bool CPlaceboRendererGL::Register()
{
  VIDEOPLAYER::CRendererFactory::RegisterRenderer("default", CPlaceboRendererGL::Create);
  return true;
}

CPlaceboRendererGL::CPlaceboRendererGL()
{
  m_iFlags = 0;
  m_format = AV_PIX_FMT_NONE;
  m_pboUsed = false;

  std::tie(m_useDithering, m_ditherDepth) = CServiceBroker::GetWinSystem()->GetDitherSettings();
  if (m_ditherDepth == 0)
    m_ditherDepth = GetOutputBitDepth();

  m_fullRange = !CServiceBroker::GetWinSystem()->UseLimitedColor();

  m_renderSystem = dynamic_cast<CRenderSystemGL*>(CServiceBroker::GetRenderSystem());
}

CPlaceboRendererGL::~CPlaceboRendererGL()
{
  UnInit();
}

bool CPlaceboRendererGL::ValidateRenderer()
{
  if (!m_bConfigured)
    return false;

  // if its first pass, just init textures and return
  if (ValidateRenderTarget())
    return false;

  int index = m_iYUVRenderBuffer;
  const CPictureBuffer& buf = m_buffers[index];

  if (!buf.fields[0][0].id)
    return false;

  return true;
}

bool CPlaceboRendererGL::ValidateRenderTarget()
{
  if (!m_bValidated)
  {
    // function pointer for texture might change in
    // call to LoadShaders
    glFinish();
    for (int i = 0 ; i < NUM_BUFFERS ; i++)
    {
      DeleteTexture(i);
    }

    // trigger update of video filters
    m_scalingMethodGui = VS_SCALINGMETHOD_MAX;

    if (m_textureTarget == GL_TEXTURE_RECTANGLE)
      CLog::Log(LOGINFO, "Using GL_TEXTURE_RECTANGLE");
    else
      CLog::Log(LOGINFO, "Using GL_TEXTURE_2D");

    for (int i = 0; i < m_NumYUVBuffers; i++)
      CreateTexture(i);

    m_lastFrameInfo = {};
    m_bValidated = true;
    return true;
  }
  return false;
}

static void logCallback(void* priv, enum pl_log_level logLevel, const char* logMessage)
{
  switch (logLevel) 
  {
  case PL_LOG_WARN:
    CLog::Log(LOGWARNING, "[Libplacebo] {}", logMessage);
    break;
  case PL_LOG_DEBUG:
  case PL_LOG_TRACE:
    CLog::Log(LOGDEBUG, "[Libplacebo] {}", logMessage);
    break;
  case PL_LOG_ERR:
    CLog::Log(LOGERROR, "[Libplacebo] {}", logMessage);
    break;
  case PL_LOG_INFO:
    CLog::Log(LOGINFO, "[Libplacebo] {}", logMessage);
    break;
  case PL_LOG_FATAL:
    CLog::Log(LOGFATAL, "[Libplacebo] {}", logMessage);
    break;
  default:
    CLog::Log(LOGINFO, "[Libplacebo] {}", logMessage);
    break;
  }
}

void CPlaceboRendererGL::ShaderInfoCallback(void* priv, const pl_render_info* info)
{
  CPlaceboRendererGL* self = static_cast<CPlaceboRendererGL*>(priv);
  if (!info || !info->pass || !info->pass->shader)
    return;

  if (info->stage != PL_RENDER_STAGE_FRAME)
    return;

  if (info->index < 0)
    return;

  ShaderPassInfo& pass = self->m_shaderPasses[info->index];
  const char* description = info->pass->shader->description;
  pass.description = description ? description : "";
  pass.last = info->pass->last;
  pass.avg = info->pass->average;
  pass.peak = info->pass->peak;
  self->m_shaderPassCount = info->index + 1;
}

void CPlaceboRendererGL::InitCache()
{
  const std::string base = URIUtils::AddFileToFolder(
      CSpecialProtocol::TranslatePath("special://temp/"), "placebo");
  m_shaderCacheDir = URIUtils::AddFileToFolder(base, "shader");
  m_iccCacheDir = URIUtils::AddFileToFolder(base, "icc");

  if (!XFILE::CDirectory::Create(m_shaderCacheDir) ||
      !XFILE::CDirectory::Create(m_iccCacheDir))
  {
    CLog::Log(LOGWARNING, "PlaceboRendererGL: Failed to create cache directory {}", base);
    m_shaderCacheDir.clear();
    m_iccCacheDir.clear();
    return;
  }

  URIUtils::AddSlashAtEnd(m_shaderCacheDir);
  URIUtils::AddSlashAtEnd(m_iccCacheDir);

  PruneCacheDirectory(m_shaderCacheDir, SHADER_CACHE_LIMIT);
  PruneCacheDirectory(m_iccCacheDir, ICC_CACHE_LIMIT);

  struct pl_cache_params shaderParams = {};
  shaderParams.log = m_log;
  shaderParams.max_object_size = SHADER_CACHE_OBJECT_LIMIT;
  shaderParams.max_total_size = SHADER_CACHE_LIMIT;
  shaderParams.set = pl_cache_set_file;
  shaderParams.get = pl_cache_get_file;
  shaderParams.priv = m_shaderCacheDir.data();
  m_shaderCache = pl_cache_create(&shaderParams);

  struct pl_cache_params iccParams = {};
  iccParams.log = m_log;
  iccParams.max_object_size = ICC_CACHE_LIMIT;
  iccParams.max_total_size = ICC_CACHE_LIMIT;
  iccParams.set = pl_cache_set_file;
  iccParams.get = pl_cache_get_file;
  iccParams.priv = m_iccCacheDir.data();
  m_iccCache = pl_cache_create(&iccParams);

  pl_gpu_set_cache(m_gpu, m_shaderCache);

  CLog::Log(LOGDEBUG, "PlaceboRendererGL: Using shader and LUT cache in {}", base);
}

bool CPlaceboRendererGL::InitPlacebo()
{
  m_renderSystem->ResetGLErrors();

  if (!m_log)
  {
    struct pl_log_params logParams = 
    {
      .log_cb = logCallback,
      .log_priv = nullptr,
      .log_level = PL_LOG_ALL
    };
    m_log = pl_log_create(PL_API_VER, &logParams);
    if (!m_log) 
    {
      CLog::Log(LOGERROR, "PlaceboRendererGL::InitPlacebo: Log initialisation failed");
      return false;
    }
  }

  if (!m_opengl)
  {
    struct pl_opengl_params glParams = pl_opengl_default_params;
    glParams.get_proc_addr_ex = GetProcAddress;
    m_opengl = pl_opengl_create(m_log, &glParams);
    if (!m_opengl) 
    {
      CLog::Log(LOGERROR, "PlaceboRendererGL::InitPlacebo: OpenGL device creation failed");
      return false;
    }
    m_gpu = m_opengl->gpu;
  }

  if (!m_renderer)
  {
    m_renderer = pl_renderer_create(m_log, m_gpu);
    if (!m_renderer) 
    {
      CLog::Log(LOGERROR, "PlaceboRendererGL::InitPlacebo: Renderer initialisation failed");
      return false;
    }
  }

  if (!m_options)
  {
    m_options = pl_options_alloc(m_log);
    if (!m_options)
    {
      CLog::Log(LOGERROR, "PlaceboRendererGL::InitPlacebo: Render options allocation failed");
      return false;
    }
    UpdateRenderParams();
  }

  if (!m_shaderCache && !m_iccCache)
    InitCache();

  m_iccManager.Init(m_log, m_iccCache);
  m_lutManager.Init();

  return true;
}

AVPixelFormat CPlaceboRendererGL::GetSourceFormat(const VideoPicture& picture) const
{
  return picture.videoBuffer ? picture.videoBuffer->GetFormat() : AV_PIX_FMT_NONE;
}

bool CPlaceboRendererGL::Configure(const VideoPicture &picture, float fps, unsigned int orientation)
{
  m_format = GetSourceFormat(picture);
  if (m_format == AV_PIX_FMT_NONE)
  {
    CLog::Log(LOGERROR, "PlaceboRendererGL::Configure: unsupported pixel format");
    return false;
  }

  if (!InitPlacebo())
    return false;

  if (!m_videoFilterShader)
  {
    m_videoFilterShader = std::make_unique<Shaders::GL::DefaultFilterShader>();
    if (!m_videoFilterShader->CompileAndLink())
    {
      CLog::Log(LOGERROR, "PlaceboRendererGL::InitPlacebo: video filter shader failed");
      m_videoFilterShader.reset();
      return false;
    }
  }

  m_sourceWidth = picture.iWidth;
  m_sourceHeight = picture.iHeight;
  m_renderOrientation = orientation;
  m_fps = fps;

  m_iFlags = GetFlagsChromaPosition(picture.chroma_position) |
             GetFlagsStereoMode(picture.stereoMode);

  m_srcPrimaries = picture.color_primaries;
  m_toneMap = false;

  // Calculate the input frame aspect ratio.
  CalculateFrameAspectRatio(picture.iDisplayWidth, picture.iDisplayHeight);
  SetViewMode(m_videoSettings.m_ViewMode);
  ManageRenderArea();

  m_bConfigured = true;
  m_scalingMethodGui = VS_SCALINGMETHOD_MAX;
  m_scalingMethod = m_videoSettings.m_ScalingMethod;

  // Ensure that textures are recreated and rendering starts only after the 1st
  // frame is loaded after every call to Configure().
  m_bValidated = false;

  m_pboSupported = CGLExtensions::IsExtensionSupported(CGLExtensions::ARB_pixel_buffer_object);

  if (!CServiceBroker::GetWinSystem()->SetVideoOutput(&picture))
    CLog::Log(LOGWARNING, "PlaceboRendererGL::Configure: SetVideoOutput failed");

  CServiceBroker::GetWinSystem()->SetColorimetry(&picture);

  m_passthroughHDR = CServiceBroker::GetWinSystem()->SetHDR(&picture);
  CLog::Log(LOGDEBUG, "PlaceboRendererGL::Configure: HDR passthrough: {}",
            m_passthroughHDR ? "on" : "off");

  m_hdrFboActive =
      m_passthroughHDR && CServiceBroker::GetWinSystem()->SetGuiCompositing(picture.color_transfer);
  if (m_passthroughHDR && !m_hdrFboActive)
    CLog::Log(LOGWARNING, "PlaceboRendererGL::Configure: HDR passthrough active but GUI "
                          "compositing not supported by windowing system");

  m_lastFrameInfo = {};

  return true;
}

bool CPlaceboRendererGL::ConfigChanged(const VideoPicture &picture)
{
  if (picture.videoBuffer->GetFormat() != m_format)
    return true;

  return false;
}

bool CPlaceboRendererGL::SupportsLiveHDRMetadata() const
{
  return CServiceBroker::GetWinSystem()->SupportsLiveHDRMetadata();
}

bool CPlaceboRendererGL::UpdateLightMetadata(const VideoPicture& picture)
{
  // nothing to push unless the window system applies the metadata live
  if (!m_passthroughHDR || !SupportsLiveHDRMetadata())
    return true;

  return CServiceBroker::GetWinSystem()->RefreshHDRLightMetadata(&picture);
}

void CPlaceboRendererGL::AddVideoPicture(const VideoPicture &picture, int index)
{
  CPictureBuffer &buf = m_buffers[index];
  if (buf.videoBuffer)
  {
    CLog::LogF(LOGERROR, "unreleased video buffer");
    buf.videoBuffer->Release();
  }
  buf.videoBuffer = picture.videoBuffer;
  buf.videoBuffer->Acquire();
  buf.loaded = false;
  buf.m_srcPrimaries = picture.color_primaries;
  buf.m_srcColSpace = picture.color_space;
  buf.m_srcColTransfer = picture.color_transfer;
  buf.m_srcFullRange = picture.color_range == 1;
  buf.m_srcBits = picture.colorBits;
  buf.pts = picture.pts;

  buf.hasDisplayMetadata = picture.hasDisplayMetadata;
  buf.displayMetadata = picture.displayMetadata;
  buf.lightMetadata = picture.lightMetadata;
  if (picture.hasLightMetadata && picture.lightMetadata.MaxCLL)
    buf.hasLightMetadata = picture.hasLightMetadata;
  buf.hasDynamicMetadata = picture.hasDynamicMetadata;
  buf.dynamicMetadata = picture.dynamicMetadata;
  buf.doviMetadata = picture.doviMetadata;
}

void CPlaceboRendererGL::ReleaseBuffer(int idx)
{
  CPictureBuffer &buf = m_buffers[idx];
  if (buf.videoBuffer)
  {
    buf.videoBuffer->Release();
    buf.videoBuffer = nullptr;
  }
}

void CPlaceboRendererGL::GetPlaneTextureSize(CYuvPlane& plane)
{
  /* texture is assumed to be bound */
  GLint width  = 0
      , height = 0
      , border = 0;
  glGetTexLevelParameteriv(m_textureTarget, 0, GL_TEXTURE_WIDTH , &width);
  glGetTexLevelParameteriv(m_textureTarget, 0, GL_TEXTURE_HEIGHT, &height);
  glGetTexLevelParameteriv(m_textureTarget, 0, GL_TEXTURE_BORDER, &border);
  plane.texwidth  = width  - 2 * border;
  plane.texheight = height - 2 * border;
  if(plane.texwidth <= 0 || plane.texheight <= 0)
  {
    CLog::Log(LOGDEBUG, "CLinuxRendererGL::GetPlaneTextureSize - invalid size {}x{} - {}", width,
              height, border);
    /* to something that avoid division by zero */
    plane.texwidth  = 1;
    plane.texheight = 1;
  }
}

void CPlaceboRendererGL::CalculateTextureSourceRects(int source, int num_planes)
{
  CPictureBuffer& buf = m_buffers[source];
  YuvImage* im  = &buf.image;

  // calculate the source rectangle
  for(int field = 0; field < 3; field++)
  {
    for(int plane = 0; plane < num_planes; plane++)
    {
      CYuvPlane& p = buf.fields[field][plane];

      p.rect = m_sourceRect;
      p.width  = im->width;
      p.height = im->height;

      if(field != FIELD_FULL)
      {
        /* correct for field offsets and chroma offsets */
        float offset_y = 0.5f;
        if(plane != 0)
          offset_y += 0.5f;
        if(field == FIELD_BOT)
          offset_y *= -1;

        p.rect.y1 += offset_y;
        p.rect.y2 += offset_y;

        /* half the height if this is a field */
        p.height  *= 0.5f;
        p.rect.y1 *= 0.5f;
        p.rect.y2 *= 0.5f;
      }

      if(plane != 0)
      {
        p.width   /= 1 << im->cshift_x;
        p.height  /= 1 << im->cshift_y;

        p.rect.x1 /= 1 << im->cshift_x;
        p.rect.x2 /= 1 << im->cshift_x;
        p.rect.y1 /= 1 << im->cshift_y;
        p.rect.y2 /= 1 << im->cshift_y;
      }

      // protect against division by zero
      if (p.texheight == 0 || p.texwidth == 0 ||
          p.pixpertex_x == 0 || p.pixpertex_y == 0)
      {
        continue;
      }

      p.height  /= p.pixpertex_y;
      p.rect.y1 /= p.pixpertex_y;
      p.rect.y2 /= p.pixpertex_y;
      p.width   /= p.pixpertex_x;
      p.rect.x1 /= p.pixpertex_x;
      p.rect.x2 /= p.pixpertex_x;

      if (m_textureTarget == GL_TEXTURE_2D)
      {
        p.height  /= p.texheight;
        p.rect.y1 /= p.texheight;
        p.rect.y2 /= p.texheight;
        p.width   /= p.texwidth;
        p.rect.x1 /= p.texwidth;
        p.rect.x2 /= p.texwidth;
      }
    }
  }
}

void CPlaceboRendererGL::LoadPlane(CYuvPlane& plane, int type,
                                 unsigned width, unsigned height,
                                 int stride, int bpp, void* data)
{

  if (plane.pbo)
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, plane.pbo);

  int bps = bpp * KODI::UTILS::GL::glFormatElementByteCount(type);

  unsigned datatype;
  if (bpp == 2)
    datatype = GL_UNSIGNED_SHORT;
  else
    datatype = GL_UNSIGNED_BYTE;

  glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / bps);
  glBindTexture(m_textureTarget, plane.id);
  glTexSubImage2D(m_textureTarget, 0, 0, 0, width, height, type, datatype, data);

  /* check if we need to load any border pixels */
  if (height < plane.texheight)
    glTexSubImage2D( m_textureTarget, 0
                   , 0, height, width, 1
                   , type, datatype
                   , (unsigned char*)data + stride * (height-1));

  if (width  < plane.texwidth)
    glTexSubImage2D( m_textureTarget, 0
                   , width, 0, 1, height
                   , type, datatype
                   , (unsigned char*)data + bps * (width-1));

  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glBindTexture(m_textureTarget, 0);
  if (plane.pbo)
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
}

bool CPlaceboRendererGL::Flush(bool saveBuffers)
{
  pl_renderer_flush_cache(m_renderer);
  bool safe = saveBuffers && CanSaveBuffers();
  glFinish();

  for (int i = 0; i < m_NumYUVBuffers; i++)
  {
    if (!safe)
      ReleaseBuffer(i);
    DeleteTexture(i);
  }

  glFinish();
  m_bValidated = false;
  m_iYUVRenderBuffer = 0;
  m_lastFrameInfo = {};
  m_frame = {};
  m_dovi = {};

  return safe;
}

void CPlaceboRendererGL::Update()
{
  if (!m_bConfigured)
    return;

  ManageRenderArea();
  ValidateRenderTarget();
}

void CPlaceboRendererGL::RenderUpdate(int index, int index2, bool clear, unsigned int flags, unsigned int alpha)
{
  m_renderAlpha = alpha;

  if (index2 >= 0)
    m_iYUVRenderBuffer = index2;
  else
    m_iYUVRenderBuffer = index;

  if (!ValidateRenderer())
  {
    if (clear) //if clear is set, we're expected to overwrite all backbuffer pixels, even if we have nothing to render
      ClearBackBuffer();

    return;
  }

  ManageRenderArea();

  if (clear)
  {
    //draw black bars when video is not transparent, clear the entire backbuffer when it is
    if (alpha == 255)
      DrawBlackBars();
    else
      ClearBackBuffer();
  }

  if (alpha < 255)
  {
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  }
  else
  {
    glDisable(GL_BLEND);
  }

  if (m_videoFilterShader)
    m_videoFilterShader->SetAlpha(m_renderAlpha/255.0f);

  if (!Render(flags, m_iYUVRenderBuffer) && clear)
    ClearBackBuffer();

  if (index2 >= 0)
  {
    m_iYUVRenderBuffer = index;
    m_renderAlpha = alpha / 2;
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    if (m_videoFilterShader)
      m_videoFilterShader->SetAlpha(m_renderAlpha/255.0f);
    Render(flags, m_iYUVRenderBuffer);
  }

  VerifyGLState();
  glEnable(GL_BLEND);
  glFlush();
}

void CPlaceboRendererGL::ClearBackBuffer()
{
  //set the entire backbuffer to black
  //if we do a two pass render, we have to draw a quad. else we might occlude OSD elements.
  if (CServiceBroker::GetWinSystem()->GetGfxContext().GetRenderOrder() ==
      RENDER_ORDER_ALL_BACK_TO_FRONT)
  {
    CServiceBroker::GetWinSystem()->GetGfxContext().Clear(0xff000000);
  }
  else
  {
    ClearBackBufferQuad();
  }
}

void CPlaceboRendererGL::ClearBackBufferQuad()
{
  CRect windowRect(0, 0, CServiceBroker::GetWinSystem()->GetGfxContext().GetWidth(),
                   CServiceBroker::GetWinSystem()->GetGfxContext().GetHeight());
  struct Svertex
  {
    float x, y;
  };

  std::vector<Svertex> vertices{
      {windowRect.x1, windowRect.y2 * 2},
      {windowRect.x1, windowRect.y1},
      {windowRect.x2 * 2, windowRect.y1},
  };

  glDisable(GL_BLEND);

  m_renderSystem->EnableShader(ShaderMethodGL::SM_DEFAULT);
  GLint posLoc = m_renderSystem->ShaderGetPos();
  GLint uniCol = m_renderSystem->ShaderGetUniCol();

  glUniform4f(uniCol, 0.0f, 0.0f, 0.0f, 1.0f);

  GLuint vertexVBO;
  glGenBuffers(1, &vertexVBO);
  glBindBuffer(GL_ARRAY_BUFFER, vertexVBO);
  glBufferData(GL_ARRAY_BUFFER, sizeof(Svertex) * vertices.size(), vertices.data(), GL_STATIC_DRAW);

  glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, sizeof(Svertex), 0);
  glEnableVertexAttribArray(posLoc);

  glDrawArrays(GL_TRIANGLES, 0, vertices.size());

  glDisableVertexAttribArray(posLoc);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glDeleteBuffers(1, &vertexVBO);

  m_renderSystem->DisableShader();
}

void CPlaceboRendererGL::BlitTarget(CRect& dstRect)
{
  if (!m_videoFilterShader || !m_targetFbo.Texture() ||
      m_targetWidth <= 0 || m_targetHeight <= 0)
    return;

  // libplacebo renders into the offscreen target; composite it onto the backbuffer.
  glActiveTexture(GL_TEXTURE0);
  m_targetFbo.SetFiltering(GL_TEXTURE_2D, GL_NEAREST);

  m_videoFilterShader->SetSourceTexture(0);
  m_videoFilterShader->SetHeight(m_targetHeight);
  m_videoFilterShader->SetWidth(m_targetWidth);
  m_videoFilterShader->SetMatrices(glMatrixProject.Get(), glMatrixModview.Get());
  m_videoFilterShader->Enable();

  struct PackedVertex
  {
    float x, y, z;
    float u1, v1;
  } vertex[4];

  float x1 = dstRect.x1 / m_targetWidth;
  float y1 = dstRect.y1 / m_targetHeight;
  float x2 = dstRect.x2 / m_targetWidth;
  float y2 = dstRect.y2 / m_targetHeight;

  // Setup vertex position values
  // top left
  vertex[0].x = m_rotatedDestCoords[0].x;
  vertex[0].y = m_rotatedDestCoords[0].y;
  vertex[0].z = 0.0f;
  vertex[0].u1 = x1;
  vertex[0].v1 = y1;

  // top right
  vertex[1].x = m_rotatedDestCoords[1].x;
  vertex[1].y = m_rotatedDestCoords[1].y;
  vertex[1].z = 0.0f;
  vertex[1].u1 = x2;
  vertex[1].v1 = y1;

  // bottom right
  vertex[2].x = m_rotatedDestCoords[2].x;
  vertex[2].y = m_rotatedDestCoords[2].y;
  vertex[2].z = 0.0f;
  vertex[2].u1 = x2;
  vertex[2].v1 = y2;

  // bottom left
  vertex[3].x = m_rotatedDestCoords[3].x;
  vertex[3].y = m_rotatedDestCoords[3].y;
  vertex[3].z = 0.0f;
  vertex[3].u1 = x1;
  vertex[3].v1 = y2;
  const GLubyte idx[4] = {0, 1, 3, 2};

  GLuint vertexVBO = 0;
  GLuint indexVBO = 0;
  glGenBuffers(1, &vertexVBO);
  glBindBuffer(GL_ARRAY_BUFFER, vertexVBO);
  glBufferData(GL_ARRAY_BUFFER, sizeof(vertex), vertex, GL_STATIC_DRAW);

  const GLint vertLoc = m_videoFilterShader->GetVertexLoc();
  const GLint loc = m_videoFilterShader->GetCoordLoc();

  glVertexAttribPointer(vertLoc, 3, GL_FLOAT, 0, sizeof(PackedVertex),
                        reinterpret_cast<const GLvoid*>(offsetof(PackedVertex, x)));
  glVertexAttribPointer(loc, 2, GL_FLOAT, 0, sizeof(PackedVertex),
                        reinterpret_cast<const GLvoid*>(offsetof(PackedVertex, u1)));

  glEnableVertexAttribArray(vertLoc);
  glEnableVertexAttribArray(loc);

  glGenBuffers(1, &indexVBO);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indexVBO);
  glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);

  glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, nullptr);

  glDisableVertexAttribArray(loc);
  glDisableVertexAttribArray(vertLoc);

  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
  glDeleteBuffers(1, &vertexVBO);
  glDeleteBuffers(1, &indexVBO);

  m_videoFilterShader->Disable();

  glBindTexture(GL_TEXTURE_2D, 0);
}

//draw black bars around the video quad, this is more efficient than glClear()
//since it only sets pixels to black that aren't going to be overwritten by the video
void CPlaceboRendererGL::DrawBlackBars()
{
  glDisable(GL_BLEND);

  struct Svertex
  {
    float x,y,z;
  };
  Svertex vertices[24];
  GLubyte count = 0;

  m_renderSystem->EnableShader(ShaderMethodGL::SM_DEFAULT);
  GLint posLoc = m_renderSystem->ShaderGetPos();
  GLint uniCol = m_renderSystem->ShaderGetUniCol();

  glUniform4f(uniCol, 0.0f, 0.0f, 0.0f, 1.0f);

  int osWindowWidth = CServiceBroker::GetWinSystem()->GetGfxContext().GetWidth();
  int osWindowHeight = CServiceBroker::GetWinSystem()->GetGfxContext().GetHeight();

  //top quad
  if (m_destRect.y1 > 0.0f)
  {
    GLubyte quad = count;
    vertices[quad].x = 0.0;
    vertices[quad].y = 0.0;
    vertices[quad].z = 0;
    vertices[quad+1].x = osWindowWidth;
    vertices[quad+1].y = 0;
    vertices[quad+1].z = 0;
    vertices[quad+2].x = osWindowWidth;
    vertices[quad+2].y = m_destRect.y1;
    vertices[quad+2].z = 0;
    vertices[quad+3] = vertices[quad+2];
    vertices[quad+4].x = 0;
    vertices[quad+4].y = m_destRect.y1;
    vertices[quad+4].z = 0;
    vertices[quad+5] = vertices[quad];
    count += 6;
  }

  // bottom quad
  if (m_destRect.y2 < osWindowHeight)
  {
    GLubyte quad = count;
    vertices[quad].x = 0.0;
    vertices[quad].y = m_destRect.y2;
    vertices[quad].z = 0;
    vertices[quad+1].x = osWindowWidth;
    vertices[quad+1].y = m_destRect.y2;
    vertices[quad+1].z = 0;
    vertices[quad+2].x = osWindowWidth;
    vertices[quad+2].y = osWindowHeight;
    vertices[quad+2].z = 0;
    vertices[quad+3] = vertices[quad+2];
    vertices[quad+4].x = 0;
    vertices[quad+4].y = osWindowHeight;
    vertices[quad+4].z = 0;
    vertices[quad+5] = vertices[quad];
    count += 6;
  }

  // left quad
  if (m_destRect.x1 > 0.0f)
  {
    GLubyte quad = count;
    vertices[quad].x = 0.0;
    vertices[quad].y = m_destRect.y1;
    vertices[quad].z = 0;
    vertices[quad+1].x = m_destRect.x1;
    vertices[quad+1].y = m_destRect.y1;
    vertices[quad+1].z = 0;
    vertices[quad+2].x = m_destRect.x1;
    vertices[quad+2].y = m_destRect.y2;
    vertices[quad+2].z = 0;
    vertices[quad+3] = vertices[quad+2];
    vertices[quad+4].x = 0;
    vertices[quad+4].y = m_destRect.y2;
    vertices[quad+4].z = 0;
    vertices[quad+5] = vertices[quad];
    count += 6;
  }

  // right quad
  if (m_destRect.x2 < osWindowWidth)
  {
    GLubyte quad = count;
    vertices[quad].x = m_destRect.x2;
    vertices[quad].y = m_destRect.y1;
    vertices[quad].z = 0;
    vertices[quad+1].x = osWindowWidth;
    vertices[quad+1].y = m_destRect.y1;
    vertices[quad+1].z = 0;
    vertices[quad+2].x = osWindowWidth;
    vertices[quad+2].y = m_destRect.y2;
    vertices[quad+2].z = 0;
    vertices[quad+3] = vertices[quad+2];
    vertices[quad+4].x = m_destRect.x2;
    vertices[quad+4].y = m_destRect.y2;
    vertices[quad+4].z = 0;
    vertices[quad+5] = vertices[quad];
    count += 6;
  }

  GLuint vertexVBO;

  glGenBuffers(1, &vertexVBO);
  glBindBuffer(GL_ARRAY_BUFFER, vertexVBO);
  glBufferData(GL_ARRAY_BUFFER, sizeof(Svertex)*count, &vertices[0], GL_STATIC_DRAW);

  glVertexAttribPointer(posLoc, 3, GL_FLOAT, GL_FALSE, sizeof(Svertex), 0);
  glEnableVertexAttribArray(posLoc);

  glDrawArrays(GL_TRIANGLES, 0, count);

  glDisableVertexAttribArray(posLoc);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glDeleteBuffers(1, &vertexVBO);

  m_renderSystem->DisableShader();
}

void CPlaceboRendererGL::UnInit()
{
  CLog::Log(LOGDEBUG, "LinuxRendererGL: Cleaning up GL resources");
  std::unique_lock lock(CServiceBroker::GetWinSystem()->GetGfxContext());

  glFinish();

  // YUV textures
  for (int i = 0; i < NUM_BUFFERS; ++i)
  {
    ReleaseBuffer(i);
    DeleteTexture(i);
  }

  if (m_targetTex)
    pl_tex_destroy(m_gpu, &m_targetTex);
  m_targetFbo.Cleanup();
  m_targetWidth = 0;
  m_targetHeight = 0;

  m_videoFilterShader.reset();

  pl_options_free(&m_options);
  m_lastFrameInfo = {};
  m_frame = {};
  m_dovi = {};

  if (m_renderer)
    pl_renderer_destroy(&m_renderer);
  if (m_opengl)
    pl_opengl_destroy(&m_opengl);
  if (m_log)
    pl_log_destroy(&m_log);

  m_iccManager.Close();
  m_lutManager.Close();

  if (m_shaderCache)
    CLog::Log(LOGDEBUG, "PlaceboRendererGL: Shader cache holds {} objects",
              pl_cache_objects(m_shaderCache));
  pl_cache_destroy(&m_iccCache);
  pl_cache_destroy(&m_shaderCache);
  m_shaderCacheDir.clear();
  m_iccCacheDir.clear();

  m_gpu = nullptr;

  if (m_bConfigured)
  {
    m_hdrFboActive = false;
    CServiceBroker::GetWinSystem()->SetGuiCompositing(false);
    CServiceBroker::GetWinSystem()->SetHDR(nullptr);
    m_passthroughHDR = false;
    CServiceBroker::GetWinSystem()->SetColorimetry(nullptr);
    CServiceBroker::GetWinSystem()->SetVideoOutput(nullptr);
  }

  // cleanup framebuffer object if it was in use
  m_bValidated = false;
  m_bConfigured = false;
}

bool CPlaceboRendererGL::IsGuiLayer()
{
  return !m_hdrFboActive;
}

bool CPlaceboRendererGL::Render(unsigned int flags, int renderBuffer)
{
  // obtain current field, if interlaced
  if( flags & RENDER_FLAG_TOP)
  {
    m_currentField = FIELD_TOP;
    if (flags & RENDER_FLAG_FIELD0)
      m_firstField = FIELD_TOP;
    else if (flags & RENDER_FLAG_FIELD1)
      m_firstField = FIELD_BOT;
    else
      m_firstField = m_currentField;
  }

  else if (flags & RENDER_FLAG_BOT)
  {
    m_currentField = FIELD_BOT;
    if (flags & RENDER_FLAG_FIELD0)
      m_firstField = FIELD_BOT;
    else if (flags & RENDER_FLAG_FIELD1)
      m_firstField = FIELD_TOP;
    else
      m_firstField = m_currentField;
  }

  else
  {
    m_currentField = FIELD_FULL;
    m_firstField = FIELD_FULL;
  }

  // call texture load function
  if (!UploadTexture(renderBuffer))
  {
    return false;
  }

  if (!RenderPlacebo(renderBuffer, m_currentField))
    return false;
  AfterRenderHook(renderBuffer);
  return true;
}

bool CPlaceboRendererGL::UploadTexture(int index)
{
  if (!m_buffers[index].videoBuffer)
    return false;

  bool ret = true;

  if (!m_buffers[index].loaded)
  {
    YuvImage &dst = m_buffers[index].image;
    YuvImage src;
    m_buffers[index].videoBuffer->GetPlanes(src.plane);
    m_buffers[index].videoBuffer->GetStrides(src.stride);

    UnBindPbo(m_buffers[index]);

    if (m_format == AV_PIX_FMT_NV12)
    {
      CVideoBuffer::CopyNV12Picture(&dst, &src);
      BindPbo(m_buffers[index]);
      ret = UploadNV12Texture(index);
    }
    else if (m_format == AV_PIX_FMT_YUYV422 ||
             m_format == AV_PIX_FMT_UYVY422)
    {
      CVideoBuffer::CopyYUV422PackedPicture(&dst, &src);
      BindPbo(m_buffers[index]);
      ret = UploadPackedYUVTexture(index);
    }
    else
    {
      CVideoBuffer::CopyPicture(&dst, &src);
      BindPbo(m_buffers[index]);
      ret = UploadPlanarYUVTexture(index);
    }

    if (ret)
    {
      m_buffers[index].loaded = true;
    }
  }

  if (ret)
    CalculateTextureSourceRects(index, 3);
  return ret;
}

void CPlaceboRendererGL::DeleteTexture(int index)
{
  m_buffers[index].loaded = false;

  if (m_format == AV_PIX_FMT_NV12)
    DeleteNV12Texture(index);
  else if (m_format == AV_PIX_FMT_YUYV422 ||
           m_format == AV_PIX_FMT_UYVY422)
    DeletePackedYUVTexture(index);
  else
    DeletePlanarYUVTexture(index);
  DestroyWrappedTextures(m_buffers[index]);
}

bool CPlaceboRendererGL::CreateTexture(int index)
{
  if (m_format == AV_PIX_FMT_NV12)
  {
    CLog::Log(LOGINFO, "Creating NV12 texture");
    return CreateNV12Texture(index);
  }
  else if (m_format == AV_PIX_FMT_YUYV422 ||
           m_format == AV_PIX_FMT_UYVY422)
  {
    CLog::Log(LOGINFO, "Creating packed YUV texture");
    return CreatePackedYUVTexture(index);
  }
  else
  {
    CLog::Log(LOGINFO, "Creating Planar YUV");
    return CreatePlanarYUVTexture(index);
  }
}

GLint CPlaceboRendererGL::GetInternalFormat(GLint format, int bpp)
{
  unsigned int major, minor;
  m_renderSystem->GetRenderVersion(major, minor);
  if (bpp == 2)
  {
    if (format == GL_RED)
    {
      if (major > 2)
        return GL_R16;
      else
        return GL_LUMINANCE16;
    }
    if (format == GL_RG)
      return GL_RG16;
  }
  else
  {
    if (format == GL_RED)
    {
      if (major > 2)
        return GL_R8;
      else
        return GL_LUMINANCE;
    }
    if (format == GL_RG)
      return GL_RG8;
  }

  return format;
}

//********************************************************************************************************
// YUV texture creation, deletion, copying + clearing
//********************************************************************************************************

bool CPlaceboRendererGL::CreatePlanarYUVTexture(int index)
{
  /* since we also want the field textures, pitch must be texture aligned */
  unsigned p;

  CPictureBuffer &buf = m_buffers[index];
  YuvImage &im = m_buffers[index].image;
  GLuint *pbo = m_buffers[index].pbo;

  DeletePlanarYUVTexture(index);

  im.height = m_sourceHeight;
  im.width = m_sourceWidth;
  // Chroma subsampling and bit depth derived from libavutil's pixdesc API,
  // avoiding a parallel per-pix_fmt switch. Works for any planar YUV pix_fmt
  // (4:2:0 / 4:2:2 / 4:4:4 at any supported bit depth).
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(m_format);
  im.cshift_x = desc ? desc->log2_chroma_w : 1;
  im.cshift_y = desc ? desc->log2_chroma_h : 1;
  buf.m_srcTextureBits = desc ? desc->comp[0].depth : 8;
  im.bpp = (buf.m_srcTextureBits > 8) ? 2 : 1;

  im.stride[0] = im.bpp * im.width;
  im.stride[1] = im.bpp * (im.width >> im.cshift_x);
  im.stride[2] = im.bpp * (im.width >> im.cshift_x);

  im.planesize[0] = im.stride[0] * im.height;
  im.planesize[1] = im.stride[1] * (im.height >> im.cshift_y);
  im.planesize[2] = im.stride[2] * (im.height >> im.cshift_y);

  bool pboSetup = false;
  if (m_pboUsed)
  {
    pboSetup = true;
    glGenBuffers(3, pbo);

    for (int i = 0; i < 3; i++)
    {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[i]);
      glBufferData(GL_PIXEL_UNPACK_BUFFER, im.planesize[i] + PBO_OFFSET, 0, GL_STREAM_DRAW);
      void* pboPtr = glMapBuffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY);
      if (pboPtr)
      {
        im.plane[i] = (uint8_t*) pboPtr + PBO_OFFSET;
        memset(im.plane[i], 0, im.planesize[i]);
      }
      else
      {
        CLog::Log(LOGWARNING,"GL: failed to set up pixel buffer object");
        pboSetup = false;
        break;
      }
    }

    if (!pboSetup)
    {
      for (int i = 0; i < 3; i++)
      {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[i]);
        glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
      }
      glDeleteBuffers(3, pbo);
      memset(m_buffers[index].pbo, 0, sizeof(m_buffers[index].pbo));
    }

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  }

  if (!pboSetup)
  {
    for (int i = 0; i < 3; i++)
      im.plane[i] = new uint8_t[im.planesize[i]];
  }

  for(int f = 0;f<MAX_FIELDS;f++)
  {
    for(p = 0;p<YuvImage::MAX_PLANES;p++)
    {
      if (!glIsTexture(m_buffers[index].fields[f][p].id))
      {
        glGenTextures(1, &m_buffers[index].fields[f][p].id);
        VerifyGLState();
      }
      m_buffers[index].fields[f][p].pbo = pbo[p];
    }
  }

  // YUV
  for (int f = FIELD_FULL; f<=FIELD_BOT ; f++)
  {
    int fieldshift = (f==FIELD_FULL) ? 0 : 1;
    CYuvPlane (&planes)[YuvImage::MAX_PLANES] = m_buffers[index].fields[f];

    planes[0].texwidth  = im.width;
    planes[0].texheight = im.height >> fieldshift;

    planes[1].texwidth  = planes[0].texwidth  >> im.cshift_x;
    planes[1].texheight = planes[0].texheight >> im.cshift_y;
    planes[2].texwidth  = planes[0].texwidth  >> im.cshift_x;
    planes[2].texheight = planes[0].texheight >> im.cshift_y;

    for (int p = 0; p < 3; p++)
    {
      planes[p].pixpertex_x = 1;
      planes[p].pixpertex_y = 1;
    }

    for (int p = 0; p < 3; p++)
    {
      CYuvPlane &plane = planes[p];
      if (plane.texwidth * plane.texheight == 0)
        continue;

      glBindTexture(m_textureTarget, plane.id);
      GLint internalformat;
      internalformat = GetInternalFormat(GL_RED, im.bpp);
      plane.internalFormat = internalformat;
      if (im.bpp == 2)
        glTexImage2D(m_textureTarget, 0, internalformat, plane.texwidth, plane.texheight, 0, GL_RED, GL_UNSIGNED_SHORT, NULL);
      else
        glTexImage2D(m_textureTarget, 0, internalformat, plane.texwidth, plane.texheight, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);

      glTexParameteri(m_textureTarget, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(m_textureTarget, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      VerifyGLState();
    }
  }
  return true;
}

void CPlaceboRendererGL::DestroyWrappedTextures(CPictureBuffer& buf)
{
  for (int f = 0; f < MAX_FIELDS; f++)
  {
    for (int i = 0; i < YuvImage::MAX_PLANES; i++)
    {
      if (buf.fields[f][i].wrapped && m_gpu)
      {
        pl_tex_destroy(m_gpu, &buf.fields[f][i].wrapped);
        buf.fields[f][i].wrappedId = 0;
      }
    }
  }
}

void CPlaceboRendererGL::DeletePlanarYUVTexture(int index)
{
  YuvImage &im = m_buffers[index].image;
  GLuint *pbo = m_buffers[index].pbo;

  if (m_buffers[index].fields[FIELD_FULL][0].id == 0)
    return;

  /* finish up all textures, and delete them */
  for(int f = 0;f<MAX_FIELDS;f++)
  {
    for(int p = 0;p<YuvImage::MAX_PLANES;p++)
    {
      if (m_buffers[index].fields[f][p].id)
      {
        if (glIsTexture(m_buffers[index].fields[f][p].id))
          glDeleteTextures(1, &m_buffers[index].fields[f][p].id);
        m_buffers[index].fields[f][p].id = 0;
      }
    }
  }

  for(int p = 0;p<YuvImage::MAX_PLANES;p++)
  {
    if (pbo[p])
    {
      if (im.plane[p])
      {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[p]);
        glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
        im.plane[p] = NULL;
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      }
      glDeleteBuffers(1, pbo + p);
      pbo[p] = 0;
    }
    else
    {
      if (im.plane[p])
      {
        delete[] im.plane[p];
        im.plane[p] = NULL;
      }
    }
  }
}

bool CPlaceboRendererGL::UploadPlanarYUVTexture(int source)
{
  CPictureBuffer& buf = m_buffers[source];
  YuvImage* im = &buf.image;

  VerifyGLState();

  glPixelStorei(GL_UNPACK_ALIGNMENT,1);

  LoadPlane(buf.fields[FIELD_FULL][0], GL_RED,
            im->width, im->height,
            im->stride[0], im->bpp, im->plane[0]);

  LoadPlane(buf.fields[FIELD_FULL][1], GL_RED,
            im->width >> im->cshift_x, im->height >> im->cshift_y,
            im->stride[1], im->bpp, im->plane[1]);

  LoadPlane(buf.fields[FIELD_FULL][2], GL_RED,
            im->width >> im->cshift_x, im->height >> im->cshift_y,
            im->stride[2], im->bpp, im->plane[2]);

  VerifyGLState();

  return true;
}

bool CPlaceboRendererGL::CreateNV12Texture(int index)
{
  // since we also want the field textures, pitch must be texture aligned
  CPictureBuffer& buf = m_buffers[index];
  YuvImage &im = buf.image;
  GLuint *pbo = buf.pbo;

  // Delete any old texture
  DeleteNV12Texture(index);

  im.height = m_sourceHeight;
  im.width  = m_sourceWidth;
  im.cshift_x = 1;
  im.cshift_y = 1;
  im.bpp = 1;

  im.stride[0] = im.width;
  im.stride[1] = im.width;
  im.stride[2] = 0;

  im.plane[0] = NULL;
  im.plane[1] = NULL;
  im.plane[2] = NULL;

  // Y plane
  im.planesize[0] = im.stride[0] * im.height;
  // packed UV plane
  im.planesize[1] = im.stride[1] * im.height / 2;
  // third plane is not used
  im.planesize[2] = 0;

  bool pboSetup = false;
  if (m_pboUsed)
  {
    pboSetup = true;
    glGenBuffers(2, pbo);

    for (int i = 0; i < 2; i++)
    {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[i]);
      glBufferData(GL_PIXEL_UNPACK_BUFFER, im.planesize[i] + PBO_OFFSET, 0, GL_STREAM_DRAW);
      void* pboPtr = glMapBuffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY);
      if (pboPtr)
      {
        im.plane[i] = (uint8_t*)pboPtr + PBO_OFFSET;
        memset(im.plane[i], 0, im.planesize[i]);
      }
      else
      {
        CLog::Log(LOGWARNING,"GL: failed to set up pixel buffer object");
        pboSetup = false;
        break;
      }
    }

    if (!pboSetup)
    {
      for (int i = 0; i < 2; i++)
      {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[i]);
        glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
      }
      glDeleteBuffers(2, pbo);
      memset(m_buffers[index].pbo, 0, sizeof(m_buffers[index].pbo));
    }

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  }

  if (!pboSetup)
  {
    for (int i = 0; i < 2; i++)
      im.plane[i] = new uint8_t[im.planesize[i]];
  }

  for(int f = 0;f<MAX_FIELDS;f++)
  {
    for(int p = 0;p<2;p++)
    {
      if (!glIsTexture(buf.fields[f][p].id))
      {
        glGenTextures(1, &buf.fields[f][p].id);
        VerifyGLState();
      }
      buf.fields[f][p].pbo = pbo[p];
    }
    buf.fields[f][2].id = buf.fields[f][1].id;
  }

  // YUV
  for (int f = FIELD_FULL; f<=FIELD_BOT ; f++)
  {
    int fieldshift = (f==FIELD_FULL) ? 0 : 1;
    CYuvPlane (&planes)[YuvImage::MAX_PLANES] = buf.fields[f];

    planes[0].texwidth  = im.width;
    planes[0].texheight = im.height >> fieldshift;

    planes[1].texwidth  = planes[0].texwidth  >> im.cshift_x;
    planes[1].texheight = planes[0].texheight >> im.cshift_y;
    planes[2].texwidth  = planes[1].texwidth;
    planes[2].texheight = planes[1].texheight;

    for (int p = 0; p < 3; p++)
    {
      planes[p].pixpertex_x = 1;
      planes[p].pixpertex_y = 1;
    }

    for(int p = 0; p < 2; p++)
    {
      CYuvPlane &plane = planes[p];
      if (plane.texwidth * plane.texheight == 0)
        continue;

      glBindTexture(m_textureTarget, plane.id);
      if (p == 1)
      {
        glTexImage2D(m_textureTarget, 0, GL_RG, plane.texwidth, plane.texheight, 0, GL_RG, GL_UNSIGNED_BYTE, NULL);
        plane.internalFormat = GetInternalFormat(GL_RG, im.bpp);
      }
      else
      {
        glTexImage2D(m_textureTarget, 0, GL_RED, plane.texwidth, plane.texheight, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
        plane.internalFormat = GetInternalFormat(GL_RED, im.bpp);
      }

      glTexParameteri(m_textureTarget, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(m_textureTarget, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      VerifyGLState();
    }
  }

  return true;
}

void CPlaceboRendererGL::DeleteNV12Texture(int index)
{
  CPictureBuffer& buf = m_buffers[index];
  YuvImage &im = buf.image;
  GLuint *pbo = buf.pbo;

  if (buf.fields[FIELD_FULL][0].id == 0)
    return;

  // finish up all textures, and delete them
  for(int f = 0;f<MAX_FIELDS;f++)
  {
    for(int p = 0;p<2;p++)
    {
      if (buf.fields[f][p].id)
      {
        if (glIsTexture(buf.fields[f][p].id))
        {
          glDeleteTextures(1, &buf.fields[f][p].id);
        }
        buf.fields[f][p].id = 0;
      }
    }
    buf.fields[f][2].id = 0;
  }

  for(int p = 0;p<2;p++)
  {
    if (pbo[p])
    {
      if (im.plane[p])
      {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[p]);
        glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
        im.plane[p] = NULL;
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      }
      glDeleteBuffers(1, pbo + p);
      pbo[p] = 0;
    }
    else
    {
      if (im.plane[p])
      {
        delete[] im.plane[p];
        im.plane[p] = NULL;
      }
    }
  }
}

bool CPlaceboRendererGL::UploadNV12Texture(int source)
{
  CPictureBuffer& buf = m_buffers[source];
  YuvImage* im = &buf.image;

  VerifyGLState();

  glPixelStorei(GL_UNPACK_ALIGNMENT, im->bpp);

  LoadPlane(buf.fields[FIELD_FULL][0], GL_RED,
            im->width, im->height,
            im->stride[0], im->bpp, im->plane[0]);

  LoadPlane(buf.fields[FIELD_FULL][1], GL_RG,
            im->width >> im->cshift_x, im->height >> im->cshift_y,
            im->stride[1], im->bpp, im->plane[1]);

  VerifyGLState();

  return true;
}

bool CPlaceboRendererGL::CreatePackedYUVTexture(int index)
{
  // since we also want the field textures, pitch must be texture aligned
  CPictureBuffer& buf = m_buffers[index];
  YuvImage &im = buf.image;
  GLuint *pbo = buf.pbo;

  // Delete any old texture
  DeletePackedYUVTexture(index);

  im.height = m_sourceHeight;
  im.width  = m_sourceWidth;
  im.cshift_x = 0;
  im.cshift_y = 0;
  im.bpp = 1;

  im.stride[0] = im.width * 2;
  im.stride[1] = 0;
  im.stride[2] = 0;

  im.plane[0] = NULL;
  im.plane[1] = NULL;
  im.plane[2] = NULL;

  // packed YUYV plane
  im.planesize[0] = im.stride[0] * im.height;
  // second plane is not used
  im.planesize[1] = 0;
  // third plane is not used
  im.planesize[2] = 0;

  bool pboSetup = false;
  if (m_pboUsed)
  {
    pboSetup = true;
    glGenBuffers(1, pbo);

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[0]);
    glBufferData(GL_PIXEL_UNPACK_BUFFER, im.planesize[0] + PBO_OFFSET, 0, GL_STREAM_DRAW);
    void* pboPtr = glMapBuffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY);
    if (pboPtr)
    {
      im.plane[0] = (uint8_t*)pboPtr + PBO_OFFSET;
      memset(im.plane[0], 0, im.planesize[0]);
    }
    else
    {
      CLog::Log(LOGWARNING,"GL: failed to set up pixel buffer object");
      pboSetup = false;
    }

    if (!pboSetup)
    {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, *pbo);
      glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
      glDeleteBuffers(1, pbo);
      memset(m_buffers[index].pbo, 0, sizeof(m_buffers[index].pbo));
    }

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  }

  if (!pboSetup)
  {
    im.plane[0] = new uint8_t[im.planesize[0]];
  }

  for(int f = 0;f<MAX_FIELDS;f++)
  {
    if (!glIsTexture(buf.fields[f][0].id))
    {
      glGenTextures(1, &buf.fields[f][0].id);
      VerifyGLState();
    }
    buf.fields[f][0].pbo = pbo[0];
    buf.fields[f][1].id = buf.fields[f][0].id;
    buf.fields[f][2].id = buf.fields[f][1].id;
  }

  // YUV
  for (int f = FIELD_FULL; f<=FIELD_BOT ; f++)
  {
    int fieldshift = (f==FIELD_FULL) ? 0 : 1;
    CYuvPlane (&planes)[YuvImage::MAX_PLANES] = buf.fields[f];

    planes[0].texwidth  = im.width / 2;
    planes[0].texheight = im.height >> fieldshift;
    planes[1].texwidth  = planes[0].texwidth;
    planes[1].texheight = planes[0].texheight;
    planes[2].texwidth  = planes[1].texwidth;
    planes[2].texheight = planes[1].texheight;

    for (int p = 0; p < 3; p++)
    {
      planes[p].pixpertex_x = 2;
      planes[p].pixpertex_y = 1;
    }

    CYuvPlane &plane = planes[0];
    if (plane.texwidth * plane.texheight == 0)
      continue;

    glBindTexture(m_textureTarget, plane.id);
    plane.internalFormat = buf.m_srcTextureBits > 8 ? GL_RGBA8 : GL_RGBA16;

    glTexImage2D(m_textureTarget, 0, GL_RGBA, plane.texwidth, plane.texheight, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);

    glTexParameteri(m_textureTarget, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(m_textureTarget, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    VerifyGLState();
  }

  return true;
}

void CPlaceboRendererGL::DeletePackedYUVTexture(int index)
{
  CPictureBuffer& buf = m_buffers[index];
  YuvImage &im = buf.image;
  GLuint *pbo = buf.pbo;

  if (buf.fields[FIELD_FULL][0].id == 0)
    return;

  // finish up all textures, and delete them
  for (int f = 0;f<MAX_FIELDS;f++)
  {
    if (buf.fields[f][0].id)
    {
      if (glIsTexture(buf.fields[f][0].id))
      {
        glDeleteTextures(1, &buf.fields[f][0].id);
      }
      buf.fields[f][0].id = 0;
    }
    buf.fields[f][1].id = 0;
    buf.fields[f][2].id = 0;
  }

  if (pbo[0])
  {
    if (im.plane[0])
    {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[0]);
      glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
      im.plane[0] = NULL;
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    glDeleteBuffers(1, pbo);
    pbo[0] = 0;
  }
  else
  {
    if (im.plane[0])
    {
      delete[] im.plane[0];
      im.plane[0] = NULL;
    }
  }
}

bool CPlaceboRendererGL::UploadPackedYUVTexture(int source)
{
  CPictureBuffer& buf = m_buffers[source];
  YuvImage* im = &buf.image;

  VerifyGLState();

  glPixelStorei(GL_UNPACK_ALIGNMENT,1);

  LoadPlane(buf.fields[FIELD_FULL][0], GL_BGRA,
            im->width / 2, im->height,
            im->stride[0], im->bpp, im->plane[0]);

  VerifyGLState();

  return true;
}

void CPlaceboRendererGL::BindPbo(CPictureBuffer& buff)
{
  if (!m_pboUsed)
    return;

  for (int i = 0; i < 3; i++)
  {
    if (buff.fields[FIELD_FULL][i].pbo)
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buff.fields[FIELD_FULL][i].pbo);
  }
}

void CPlaceboRendererGL::UnBindPbo(CPictureBuffer& buff)
{
  if (!m_pboUsed)
    return;

  for (int i = 0; i < 3; i++)
  {
    if (buff.fields[FIELD_FULL][i].pbo)
    {
      glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
  }
}

bool CPlaceboRendererGL::IsFrameEqual(const FrameInfo& a, const FrameInfo& b)
{
  return a.pts == b.pts && a.field == b.field &&
         pl_color_space_equal(&a.csp, &b.csp) &&
         pl_color_repr_equal(&a.repr, &b.repr) &&
         pl_rect2d_eq(a.crop, b.crop);
}

bool CPlaceboRendererGL::RenderParamsChanged() const
{
  return m_videoSettings != m_lastVideoSettings;
}

void CPlaceboRendererGL::SaveRenderParams()
{
  m_lastVideoSettings = m_videoSettings;
}

bool CPlaceboRendererGL::MapPlanes(pl_frame& frame, CPictureBuffer& buf)
{
  frame.num_planes = 0;
  std::memset(frame.planes, 0, sizeof(frame.planes));
  frame.num_planes = av_pix_fmt_count_planes(m_format);
  if (frame.num_planes < 0)
    return false;

  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(m_format);
  for (int p = 0; p < frame.num_planes; p++)
  {
    pl_plane& plane = frame.planes[p];
    for (int c = 0; c < desc->nb_components; c++)
    {
      if (desc->comp[c].plane == p)
        plane.component_mapping[plane.components++] = c;
    }

    for (int c = plane.components; c < 4; c++)
      plane.component_mapping[c] = PL_CHANNEL_NONE;
  }

  for (int p = 0; p < frame.num_planes; p++)
  {
    frame.planes[p].texture = WrapGLTexture(buf.fields[FIELD_FULL][p]);
    if (!frame.planes[p].texture)
      return false;
  }

  return true;
}

bool CPlaceboRendererGL::MapFrame(CPictureBuffer& buf, unsigned int field)
{
  m_frame = {};
  m_dovi = {};
  // Set up source frame. The crop is relative to the luma plane and is
  // mapped directly onto the target, so it must describe the visible part of
  // the source instead of the whole texture.
  m_frame.crop = {m_sourceRect.x1, m_sourceRect.y1, m_sourceRect.x2, m_sourceRect.y2};

  if (!MapPlanes(m_frame, buf))
    return false;

  // Set chroma location
  switch (CONF_FLAGS_CHROMA_MASK(m_iFlags))
  {
    case CONF_FLAGS_CHROMA_CENTER:
      pl_frame_set_chroma_location(&m_frame, PL_CHROMA_CENTER);
      break;
    case CONF_FLAGS_CHROMA_LEFT:
      pl_frame_set_chroma_location(&m_frame, PL_CHROMA_LEFT);
      break;
    case CONF_FLAGS_CHROMA_TOPLEFT:
      pl_frame_set_chroma_location(&m_frame, PL_CHROMA_TOP_LEFT);
      break;
  }

  // Colorspace
  pl_color_space csp = {};
  csp.primaries = pl_primaries_from_av(buf.m_srcPrimaries);
  csp.transfer = pl_transfer_from_av(buf.m_srcColTransfer);
  if (csp.primaries == PL_COLOR_PRIM_UNKNOWN)
    csp.primaries = pl_color_primaries_guess(m_sourceWidth, m_sourceHeight);
  if (csp.transfer == PL_COLOR_TRC_UNKNOWN)
    csp.transfer = PL_COLOR_TRC_BT_1886;

  // Plane Repr
  pl_color_repr repr = {};
  repr.levels = buf.m_srcFullRange ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
  repr.alpha = PL_ALPHA_NONE;
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(m_format);

  // A pl_frame has a single bit depth, so all planes are assumed to agree,
  // using the first plane/component is only valid under that constraint.
  // sample_depth is the wrapped texture's storage depth (e.g. 16 for a 10-bit
  // P010 upload), while color_depth and bit_shift are the pixel format's
  // logical depth.
  repr.bits.sample_depth = m_frame.planes[0].texture->params.format->component_depth[0];
  repr.bits.color_depth = desc->comp[0].depth;
  repr.bits.bit_shift = desc->comp[0].shift;

  repr.sys = pl_system_from_av(buf.m_srcColSpace);
  // Edge cases
  if (buf.m_srcColSpace == AVCOL_SPC_ICTCP && 
      buf.m_srcColTransfer == AVCOL_TRC_ARIB_STD_B67)
  {
    repr.sys = PL_COLOR_SYSTEM_BT_2100_HLG;
  }
  else if (std::strncmp(desc->name, "xyz", 3) == 0)
    repr.sys = PL_COLOR_SYSTEM_XYZ;
  else if (desc->flags & AV_PIX_FMT_FLAG_RGB)
  {
    repr.sys = PL_COLOR_SYSTEM_RGB;
    repr.levels = PL_COLOR_LEVELS_FULL;
    if (buf.m_srcPrimaries == AVCOL_PRI_SMPTE428)
      repr.sys = PL_COLOR_SYSTEM_XYZ;
  }
  else if (!pl_color_system_is_ycbcr_like(repr.sys))
    repr.sys = pl_color_system_guess_ycbcr(m_sourceWidth, m_sourceHeight);

  // HDR Metadata
  pl_av_hdr_metadata avHdr = {};
  if (buf.hasDisplayMetadata)
  {
    avHdr.mdm = &buf.displayMetadata;
  }
  if (buf.hasLightMetadata)
  {
    avHdr.clm = &buf.lightMetadata;
  }
  if (buf.hasDynamicMetadata)
  {
    avHdr.dhp = &buf.dynamicMetadata;
  }
  pl_map_hdr_metadata(&csp.hdr, &avHdr);

  // Dovi Metadata
  if (!buf.doviMetadata.empty())
  {
    pl_map_avdovi_metadata(
        &csp, &repr, &m_dovi,
        reinterpret_cast<const AVDOVIMetadata*>(buf.doviMetadata.data()));
  }

  m_frame.repr = repr;
  m_frame.color = csp;
  if (field == FIELD_TOP)
  {
    m_frame.field = PL_FIELD_TOP;
    m_frame.first_field = m_firstField == FIELD_TOP ? PL_FIELD_TOP : PL_FIELD_BOTTOM;
  }
  else if (field == FIELD_BOT)
  {
    m_frame.field = PL_FIELD_BOTTOM;
    m_frame.first_field = m_firstField == FIELD_TOP ? PL_FIELD_TOP : PL_FIELD_BOTTOM;
  }
  else
  {
    m_frame.field = PL_FIELD_NONE;
    m_frame.first_field = PL_FIELD_NONE;
  }

  return true;
}

void CPlaceboRendererGL::UpdateRenderParams()
{
  pl_options opts = m_options;
  pl_options_reset(opts, &pl_render_default_params);

  pl_render_params& params = opts->params;
  params.border = PL_CLEAR_SKIP;

  // CRenderManager renders bob/blend fields one at a time from the full
  // interleaved frame, so let libplacebo reconstruct the requested field.
  if (m_videoSettings.m_InterlaceMethod == VS_INTERLACEMETHOD_RENDER_BOB ||
      m_videoSettings.m_InterlaceMethod == VS_INTERLACEMETHOD_RENDER_BLEND)
  {
    opts->deinterlace_params.algo = PL_DEINTERLACE_BOB;
    params.deinterlace_params = &opts->deinterlace_params;
  }
  else
    params.deinterlace_params = nullptr;

  // Dithering
  if (m_useDithering)
  {
    opts->dither_params = {
      .method = PL_DITHER_BLUE_NOISE,
      .lut_size = 6,
      .temporal = false,
      .transfer = PL_COLOR_TRC_GAMMA22,
    };
    params.dither_params = &opts->dither_params;
  }
  else
  {
    params.dither_params = nullptr;
  }

  // Scaling
  params.plane_upscaler = &pl_filter_catmull_rom;
  params.plane_downscaler = &pl_filter_catmull_rom;
  params.disable_linear_scaling = true;
  const pl_filter_config *scaler = nullptr;
  switch (m_scalingMethod)
  {
    case VS_SCALINGMETHOD_LANCZOS3:
      scaler = &pl_filter_lanczos;
      break;
    case VS_SCALINGMETHOD_SPLINE36_FAST:
      scaler = &pl_filter_spline36;
      break;
    case VS_SCALINGMETHOD_CUBIC_CATMULL:
      scaler = &pl_filter_catmull_rom;
      break;
    case VS_SCALINGMETHOD_CUBIC_MITCHELL:
      scaler = &pl_filter_mitchell;
      break;
    case VS_SCALINGMETHOD_LINEAR:
      scaler = &pl_filter_bilinear;
      break;
    default:
      scaler = &pl_filter_bilinear;
      break;
  }
  params.upscaler = scaler;
  params.downscaler = scaler;
  params.antiringing_strength = 0.6f;

  // Color adjustments
  pl_color_adjustment& colorAdjustment = opts->color_adjustment;
  colorAdjustment = pl_color_adjustment_neutral;
  colorAdjustment.gamma = CConvertMatrix::GetGammaExponent(m_videoSettings.m_Gamma);
  colorAdjustment.hue = (m_videoSettings.m_Hue - 50.0f) / 50.0f * (float)M_PI;
  colorAdjustment.saturation = m_videoSettings.m_Saturation * 0.02f;
  colorAdjustment.contrast = m_videoSettings.m_Contrast * 0.02f;
  colorAdjustment.brightness = m_videoSettings.m_Brightness * 0.01f - 0.5f;
  params.color_adjustment = &colorAdjustment;

  // Tone mapping
  pl_color_map_params& colorMapParams = opts->color_map_params;
  colorMapParams = pl_color_map_default_params;
  colorMapParams.metadata = PL_HDR_METADATA_ANY;
  colorMapParams.gamut_mapping = &pl_gamut_map_perceptual;

  switch (m_toneMapMethod)
  {
  case VS_TONEMAPMETHOD_REINHARD:
    colorMapParams.tone_mapping_function = &pl_tone_map_reinhard;
    break;
  case VS_TONEMAPMETHOD_ACES:
    colorMapParams.tone_mapping_function = &pl_tone_map_spline;
    break;
  case VS_TONEMAPMETHOD_HABLE:
    colorMapParams.tone_mapping_function = &pl_tone_map_hable;
    break;
  case VS_TONEMAPMETHOD_BT2390:
    colorMapParams.tone_mapping_function = &pl_tone_map_bt2390;
    break;
  case VS_TONEMAPMETHOD_ST2094_10:
    colorMapParams.tone_mapping_function = &pl_tone_map_st2094_10;
    break;
  case VS_TONEMAPMETHOD_ST2094_40:
    colorMapParams.tone_mapping_function = &pl_tone_map_st2094_40;
    break;
  case VS_TONEMAPMETHOD_ST2094_10_V2:
    colorMapParams.tone_mapping_function = &pl_tone_map_st2094_10_v2;
    break;
  case VS_TONEMAPMETHOD_OFF:
  default:
    colorMapParams.tone_mapping_function = &pl_tone_map_clip;
    break;
  }

  // Contrast Recovery
  colorMapParams.contrast_smoothness = 3.5f;
  colorMapParams.contrast_recovery = 0.4f;

  params.color_map_params = &colorMapParams;

  // Render info callback
  params.info_callback = ShaderInfoCallback;
  params.info_priv = static_cast<void *>(this);
}

//********************************************************************************************************
// Libplacebo rendering
//********************************************************************************************************

bool CPlaceboRendererGL::RenderPlacebo(int index, int field)
{
  if (!m_renderer || !m_opengl || !m_gpu || !m_options)
    return false;

  const int width = static_cast<int>(std::lround(m_destRect.Width()));
  const int height = static_cast<int>(std::lround(m_destRect.Height()));
  if (width <= 0 || height <= 0)
    return false;

  CPictureBuffer& buf = m_buffers[index];

  CheckVideoParameters(index);
  m_iccManager.Update(m_log);
  m_lutManager.Update();

  CGLStateGuard stateGuard;

  if (!EnsureRenderTarget())
    return false;

  FrameInfo frameInfo = {};

  if (RenderParamsChanged())
    UpdateRenderParams();
  if (!MapFrame(buf, field))
    return false;

  frameInfo.pts = buf.pts;
  frameInfo.field = field;
  frameInfo.csp = m_frame.color;
  frameInfo.repr = m_frame.repr;
  frameInfo.crop = 
  {
    .x0 = m_destRect.x1,
    .y0 = m_destRect.y1,
    .x1 = m_destRect.x2,
    .y1 = m_destRect.y2
  };

  // The expensive libplacebo passes only need to run when the frame, the
  // geometry or the render parameters change; repeated vsyncs just re-composite
  // the cached result.
  const bool needsRender = !IsFrameEqual(frameInfo, m_lastFrameInfo) || RenderParamsChanged();

  if (needsRender)
  {
    // Render into the offscreen target, which is composited onto the
    // backbuffer below.
    pl_frame target_frame = {};
    target_frame.num_planes = 1;
    target_frame.planes[0].texture = m_targetTex;
    target_frame.planes[0].components = 3;
    target_frame.planes[0].component_mapping[0] = PL_CHANNEL_R;
    target_frame.planes[0].component_mapping[1] = PL_CHANNEL_G;
    target_frame.planes[0].component_mapping[2] = PL_CHANNEL_B;

    target_frame.crop = {m_destRect.x1, m_destRect.y1, 
                         m_destRect.x2, m_destRect.y2};

    switch (m_renderOrientation)
    {
    case 90:
      target_frame.rotation = PL_ROTATION_90;
      break;
    case 180:
      target_frame.rotation = PL_ROTATION_180;
      break;
    case 270:
      target_frame.rotation = PL_ROTATION_270;
      break;
    default:
      target_frame.rotation = PL_ROTATION_0;
    }

    const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    bool needsIcc = settings->GetBool("videoscreen.cmsenabled") && 
                    settings->GetInt("videoscreen.cmsmode") == CMS_MODE_PROFILE;
    bool needs3dLut = settings->GetBool("videoscreen.cmsenabled") && 
                    settings->GetInt("videoscreen.cmsmode") == CMS_MODE_3DLUT;
    if (needsIcc)
      target_frame.icc = m_iccManager.m_icc;
    if (needs3dLut)
      target_frame.lut = m_lutManager.GetLutObj();

    pl_color_repr target_repr = {};
    target_repr.sys = PL_COLOR_SYSTEM_RGB;
    target_repr.levels = m_fullRange ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
    target_repr.alpha = PL_ALPHA_INDEPENDENT;

    target_repr.bits.color_depth = m_ditherDepth;
    target_repr.bits.sample_depth = m_ditherDepth;

    pl_color_space target_csp = {};
    target_csp.primaries = needs3dLut ? m_lutManager.GetInputPrimaries() : PL_COLOR_PRIM_BT_709;
    target_csp.transfer = PL_COLOR_TRC_GAMMA22;
    target_frame.repr = target_repr;
    target_frame.color = target_csp;

    // Target max and min luminance. Icc profiles will override this.
    // TODO: Make this a user facing option.
    target_frame.color.hdr.max_luma = PL_COLOR_SDR_WHITE;
    target_frame.color.hdr.min_luma = 0.0f;

    if (m_passthroughHDR)
    {
      target_frame.color = m_frame.color;
    }

    if (!pl_render_image(m_renderer, &m_frame, &target_frame, &m_options->params))
    {
      CLog::Log(LOGERROR, "PlaceboRendererGL: Failed to render frame");
      return false;
    }

    m_lastFrameInfo = frameInfo;
    SaveRenderParams();
  }

  stateGuard.Restore();
  BlitTarget(m_destRect);

  return true;
}

bool CPlaceboRendererGL::EnsureRenderTarget()
{
  const int targetWidth = m_viewRect.Width();
  const int targetHeight = m_viewRect.Height();

  if (m_targetFbo.IsValid() &&
      m_targetWidth == targetWidth &&
      m_targetHeight == targetHeight)
  {
    return true;
  }

  if (m_targetTex)
    pl_tex_destroy(m_gpu, &m_targetTex);

  if (!m_targetFbo.Initialize())
  {
    CLog::Log(LOGERROR, "GL: Error initializing FBO");
    return false;
  }

  GLenum internalFormat = GL_RGB10_A2;
  if (!m_targetFbo.CreateAndBindToTexture(GL_TEXTURE_2D, targetWidth, targetHeight,
                                        internalFormat, GL_UNSIGNED_BYTE, GL_NEAREST))
  {
    CLog::Log(LOGERROR, "GL: Error creating texture and binding to FBO");
    return false;
  }

  pl_opengl_wrap_params params = {};
  params.framebuffer = m_targetFbo.FBO();
  params.width = targetWidth;
  params.height = targetHeight;
  params.iformat = internalFormat;

  m_targetTex = pl_opengl_wrap(m_gpu, &params);
  if (!m_targetTex)
  {
    CLog::Log(LOGERROR, "PlaceboRendererGL: Failed to wrap backbuffer");
    return false;
  }

  m_targetWidth = targetWidth;
  m_targetHeight = targetHeight;
  m_lastFrameInfo = {};

  return true;
}

pl_tex CPlaceboRendererGL::WrapGLTexture(CYuvPlane& plane)
{
  m_renderSystem->ResetGLErrors();

  if (!plane.id)
  {
    if (plane.wrapped)
      pl_tex_destroy(m_gpu, &plane.wrapped);
    return nullptr;
  }

  int planeHeight = (int)plane.texheight;
  int planeWidth = (int)plane.texwidth;
  if (plane.wrapped && plane.wrappedId == plane.id &&
      plane.wrappedFormat == plane.internalFormat &&
      planeHeight == plane.wrapped->params.h &&
      planeWidth == plane.wrapped->params.w)
  {
    return plane.wrapped;
  }

  if (plane.wrapped)
    pl_tex_destroy(m_gpu, &plane.wrapped);

  pl_opengl_wrap_params params{};
  params.texture = plane.id;
  params.width = plane.texwidth;
  params.height = plane.texheight;
  params.iformat = plane.internalFormat;
  params.target = m_textureTarget;

  plane.wrapped = pl_opengl_wrap(m_gpu, &params);
  if (!plane.wrapped)
  {
    CLog::Log(LOGERROR, "PlaceboRendererGL: Failed to wrap texture {} (w={}, h={}, fmt={})",
              plane.id, plane.texwidth, plane.texheight, plane.internalFormat);
    return nullptr;
  }
  plane.wrappedId = plane.id;
  plane.wrappedFormat = plane.internalFormat;

  return plane.wrapped;
}

bool CPlaceboRendererGL::SupportsMultiPassRendering()
{
  return false; // Single-pass only
}

bool CPlaceboRendererGL::Supports(ERENDERFEATURE feature) const
{
  switch (feature)
  {
  case RENDERFEATURE_TONEMAP:
  case RENDERFEATURE_HUE:
  case RENDERFEATURE_SATURATION:
  case RENDERFEATURE_CONTRAST:
  case RENDERFEATURE_BRIGHTNESS:
  case RENDERFEATURE_PIXEL_RATIO:
  case RENDERFEATURE_ZOOM:
    return true;
  case RENDERFEATURE_GAMMA:
    return !m_streamIsHDR;
  default:
    return false;
  }
}

bool CPlaceboRendererGL::Supports(ESCALINGMETHOD method) const
{
  return method == VS_SCALINGMETHOD_CUBIC_CATMULL ||
         method == VS_SCALINGMETHOD_CUBIC_MITCHELL ||
         method == VS_SCALINGMETHOD_LANCZOS3 ||
         method == VS_SCALINGMETHOD_LINEAR ||
         method == VS_SCALINGMETHOD_SPLINE36;
}

CRenderInfo CPlaceboRendererGL::GetRenderInfo()
{
  CRenderInfo info;
  info.max_buffer_size = NUM_BUFFERS;
  return info;
}

DEBUG_INFO_VIDEO CPlaceboRendererGL::GetDebugInfo(int idx)
{
  DEBUG_INFO_VIDEO info;
  if (idx < 0 || idx >= m_NumYUVBuffers)
    return info;

  const CPictureBuffer& buf = m_buffers[idx];
  const auto toDouble = [](const AVRational& r)
  {
    return r.den ? static_cast<double>(r.num) / r.den : 0.0;
  };

  const char* px = av_get_pix_fmt_name(m_format);
  const char* mt = pl_color_system_name(m_frame.repr.sys);
  const char* tr = pl_color_transfer_name(m_frame.color.transfer);

  const std::string pixel = px ? px : "unknown";
  const std::string matrix = mt ? mt : "unknown";
  const std::string transfer = tr ? tr : "unknown";

  const int bits = buf.m_srcBits > 0 ? buf.m_srcBits : 8;
  const int maxVal = 1 << std::min(bits, 16);
  const int rangeMin = buf.m_srcFullRange ? 0 : (maxVal * 16) / 256;
  const int rangeMax = buf.m_srcFullRange ? maxVal - 1 : (maxVal * 235) / 256;

  info.videoSource = StringUtils::Format(
      "Source: {}x{}, fr: {:.3f}, pixel: {} {}-bit, range: {}-{}\n matx: {}\n trc: {}",
      m_sourceWidth, m_sourceHeight, m_fps, pixel, bits, rangeMin, rangeMax, matrix, transfer);

  info.metaPrim = "Primaries (meta): ";
  if (buf.hasDisplayMetadata && buf.displayMetadata.has_primaries &&
      buf.displayMetadata.display_primaries[0][0].num)
  {
    const AVMasteringDisplayMetadata& md = buf.displayMetadata;
    info.metaPrim += StringUtils::Format(
        "R({:.3f} {:.3f}), G({:.3f} {:.3f}), B({:.3f} {:.3f}), WP({:.3f} {:.3f})",
        toDouble(md.display_primaries[0][0]), toDouble(md.display_primaries[0][1]),
        toDouble(md.display_primaries[1][0]), toDouble(md.display_primaries[1][1]),
        toDouble(md.display_primaries[2][0]), toDouble(md.display_primaries[2][1]),
        toDouble(md.white_point[0]), toDouble(md.white_point[1]));
  }
  else
    info.metaPrim += "none";

  info.metaLight = "HDR light (meta): ";
  if (buf.hasDisplayMetadata && buf.displayMetadata.has_luminance &&
      buf.displayMetadata.max_luminance.num)
  {
    info.metaLight += StringUtils::Format(
        "max ML: {:.0f}, min ML: {:.4f}", toDouble(buf.displayMetadata.max_luminance),
        toDouble(buf.displayMetadata.min_luminance));
    if (buf.hasLightMetadata && buf.lightMetadata.MaxCLL)
      info.metaLight += StringUtils::Format(", max CLL: {}, max FALL: {}",
                                            buf.lightMetadata.MaxCLL, buf.lightMetadata.MaxFALL);
  }
  else
    info.metaLight += "none";

  info.shader = "Shader:";
  if (m_shaderPassCount == 0)
    info.shader += " none";
  double totalShaderTime = 0.0;
  for (int i = 0; i < m_shaderPassCount; ++i)
  {
    const ShaderPassInfo& pass = m_shaderPasses[i];
    info.shader += StringUtils::Format("\n    {}: {} | avg {:.3f}ms peak {:.3f}ms", i,
                                        pass.description.empty() ? "?" : pass.description,
                                        pass.avg / 1e6, pass.peak / 1e6);
    totalShaderTime += pass.last / 1e6;
  }
  info.shader += StringUtils::Format("\n  Render time: {:.3f}ms", totalShaderTime);

  if (m_shaderCache)
    info.shader += StringUtils::Format("\n  cache: {} objects", pl_cache_objects(m_shaderCache));

  info.render = "Render:";
  if (m_options)
  {
    const pl_render_params& params = m_options->params;
    const char* up = params.upscaler ? params.upscaler->name : "none";
    const char* down = params.downscaler ? params.downscaler->name : "none";
    const char* plane = params.plane_upscaler ? params.plane_upscaler->name : "none";
    const char* tone = (params.color_map_params && params.color_map_params->tone_mapping_function)
                           ? params.color_map_params->tone_mapping_function->name
                           : "none";
    const char* gamut = (params.color_map_params && params.color_map_params->gamut_mapping)
                            ? params.color_map_params->gamut_mapping->name
                            : "none";
    info.render = StringUtils::Format(
        "Render: up={} down={} plane={}, tonemap={}, gamut={}", up, down, plane, tone, gamut);

    const char* dither = "off";
    if (params.dither_params)
    {
      switch (params.dither_params->method)
      {
      case PL_DITHER_BLUE_NOISE:
        dither = "blue_noise";
        break;
      case PL_DITHER_ORDERED_LUT:
        dither = "ordered_lut";
        break;
      case PL_DITHER_ORDERED_FIXED:
        dither = "ordered_fixed";
        break;
      case PL_DITHER_WHITE_NOISE:
        dither = "white_noise";
        break;
      default:
        dither = "unknown";
        break;
      }
    }
    info.render += StringUtils::Format(", dither={}/{}bit", dither, m_ditherDepth);
  }
  info.render += StringUtils::Format(
      ", target={}x{}, passthrough={}, tonemapactive={}",
      m_targetWidth, m_targetHeight,
      m_passthroughHDR ? "on" : "off", m_toneMap ? "on" : "off");

  return info;
}

void CPlaceboRendererGL::CheckVideoParameters(int index)
{
  const CPictureBuffer& buf = m_buffers[index];
  const ETONEMAPMETHOD& toneMapMethod = m_videoSettings.m_ToneMapMethod;
  const ESCALINGMETHOD& scalingMethod = m_videoSettings.m_ScalingMethod;

  if (m_scalingMethod != scalingMethod)
  {
    m_scalingMethod = scalingMethod;
  }

  if (buf.m_srcPrimaries != m_srcPrimaries)
  {
    m_srcPrimaries = buf.m_srcPrimaries;
  }

  bool toneMap = false;
  const bool streamIsHDRPQ =
      (buf.m_srcColTransfer == AVCOL_TRC_SMPTE2084 && buf.m_srcPrimaries == AVCOL_PRI_BT2020);
  const bool streamIsHDR =
      buf.m_srcPrimaries == AVCOL_PRI_BT2020 && (buf.m_srcColTransfer == AVCOL_TRC_SMPTE2084 ||
                                                 buf.m_srcColTransfer == AVCOL_TRC_ARIB_STD_B67);


  m_streamIsHDR = streamIsHDR;

  if (!m_passthroughHDR && streamIsHDRPQ && toneMapMethod != VS_TONEMAPMETHOD_OFF)
  {
    toneMap = true;
  }

  if (toneMap != m_toneMap || toneMapMethod != m_toneMapMethod)
  {
    //! @todo HACK for #28468; clean up properly in Piers beta 2
    if (toneMap != m_toneMap)
    {
      VideoPicture tmp{};
      tmp.color_space = toneMap ? AVCOL_SPC_UNSPECIFIED : buf.m_srcColSpace;
      tmp.iWidth = m_sourceWidth;
      tmp.iHeight = m_sourceHeight;
      CServiceBroker::GetWinSystem()->SetColorimetry(&tmp);
    }

    m_toneMap = toneMap;
    m_toneMapMethod = toneMapMethod;
  }
}

AVColorPrimaries CPlaceboRendererGL::GetSrcPrimaries(AVColorPrimaries srcPrimaries, unsigned int width, unsigned int height)
{
  (void)width;
  (void)height;
  return srcPrimaries;
}

int CPlaceboRendererGL::GetOutputBitDepth() const
{
  GLint r = 0;
  glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_BACK_LEFT,
                                        GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE, &r);
  CLog::Log(LOGDEBUG, "Output bit depth: {}bit", r);
  
  return r ? r : 8;
}