// SPDX-License-Identifier: AGPL-3.0-or-later
// services 内部的 UWP 工厂声明（不是契约；只给 UiServices.cpp 装配用）。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/contracts/IUiServices.h"

#include <memory>
#include <string>

namespace ui::services
{

struct AuthxCredentials;

std::unique_ptr<ui::IHttpClient> CreateHttpClientUwp();
std::unique_ptr<ui::IStorage> CreateLocalStateStorage();
std::unique_ptr<ui::IImageDecoder> CreateImageDecoderUwp();
std::unique_ptr<ui::IServerDiscovery> CreateServerDiscoveryUwp();

// 从包内 Assets/authx.json（或 DEVHOOKS 的编译期常量 / LocalState\dev-authx.json）读取口令。
// 缺失时返回空凭据并写 error（不抛异常：界面应显示可诊断的错误而不是崩溃）。
AuthxCredentials LoadAuthxCredentialsFromPackage(std::string* error);

} // namespace ui::services
