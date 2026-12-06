// SPDX-License-Identifier: GPL-2.0-or-later
// 契约 contracts/PlaybackTypes.h 里 CRect 的成员实现（契约只声明不实现）。
// 来源：Kodi utils/Geometry.h 的 CRectGen<T>。
//
// 归渲染模块实现的原因：只有渲染几何用得到 Intersect/GetQuad（BaseRenderer::CalcNormalRenderRect、
// RendererBase::ReorderDrawPoints）。其他模块要用就 include 契约头，符号在这里。

#include "kodi/contracts/PlaybackTypes.h"

#include <algorithm>

void CRect::Intersect(const CRect& rect)
{
  const float l = std::max(x1, rect.x1);
  const float t = std::max(y1, rect.y1);
  float r = std::min(x2, rect.x2);
  float b = std::min(y2, rect.y2);

  // 完全不相交时退化成零面积矩形（而不是负宽高）：下游按面积判空
  if (r < l)
    r = l;
  if (b < t)
    b = t;

  x1 = l;
  y1 = t;
  x2 = r;
  y2 = b;
}

void CRect::Union(const CRect& rect)
{
  x1 = std::min(x1, rect.x1);
  y1 = std::min(y1, rect.y1);
  x2 = std::max(x2, rect.x2);
  y2 = std::max(y2, rect.y2);
}

void CRect::GetQuad(CPoint (&points)[4]) const
{
  GetQuad(&points[0]);
}

void CRect::GetQuad(CPoint* points) const
{
  // 顺序：0 左上、1 右上、2 右下、3 左下（BaseRenderer::ReorderDrawPoints 依赖此约定）
  points[0] = CPoint(x1, y1);
  points[1] = CPoint(x2, y1);
  points[2] = CPoint(x2, y2);
  points[3] = CPoint(x1, y2);
}
