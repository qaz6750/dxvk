#pragma once
#include <windows.h>
#include <dxgiformat.h>
#include "qcdx_video.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const GUID DXVA_NoEncrypt;
typedef struct DxvkVideoProfile {
  const GUID* guid;
  UINT mask;
  DXGI_FORMAT format;
  UINT raw, targets, pictureBytes, matrixBytes, sliceBytes, statusBytes;
} DxvkVideoProfile;

typedef struct DxvkVideoReport {
  UINT index, feedback;
  UCHAR field, bottom;
} DxvkVideoReport;

extern const DxvkVideoProfile dxvkVideoProfiles[6];
HRESULT dxvkVideoPicture(const DxvkVideoProfile* profile, const void* data, UINT bytes, DxvkVideoReport* report);
HRESULT dxvkVideoSlices(const DxvkVideoProfile* profile, void* data, UINT bytes, UINT base, UINT streamBytes);
void dxvkVideoStatus(const DxvkVideoProfile* profile, void* data, const DxvkVideoReport* report);

#ifdef __cplusplus
}
#endif
