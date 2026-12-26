// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Written from Microsoft's documentation of CryptProtectData,
// INetFwPolicy2 and INetFwRule (Windows Firewall with Advanced Security),
// and ShellExecuteEx's "runas" verb.

#include <OpenDesktopVR/StreamKeys.hpp>

#include <OpenDesktopVR/FileUtil.hpp>
#include <OpenDesktopVR/Log.hpp>
#include <OpenDesktopVR/StreamNet.hpp>
#include <OpenDesktopVR/StringUtil.hpp>

#include <Windows.h>

#include <dpapi.h>
#include <netfw.h>
#include <shellapi.h>

#include <winrt/base.h>

#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <vector>

namespace OpenDesktopVR::Streams {

namespace {

constexpr char Entropy[] = "Open Desktop VR streams key 1";

std::optional<std::vector<uint8_t>> ReadFile(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (bytes.size() > 64 * 1024) {
    return std::nullopt;
  }
  return bytes;
}

// A BSTR for COM calls, freed when done
class Bstr {
 public:
  explicit Bstr(std::wstring_view text) : mValue(SysAllocStringLen(text.data(), static_cast<UINT>(text.size()))) {
  }
  ~Bstr() {
    SysFreeString(mValue);
  }
  Bstr(const Bstr&) = delete;
  Bstr& operator=(const Bstr&) = delete;
  BSTR Get() const noexcept {
    return mValue;
  }

 private:
  BSTR mValue;
};

std::wstring Read(BSTR value) {
  std::wstring text = value ? std::wstring(value, SysStringLen(value)) : std::wstring {};
  SysFreeString(value);
  return text;
}

winrt::com_ptr<INetFwRules> Rules() {
  auto policy = winrt::create_instance<INetFwPolicy2>(__uuidof(NetFwPolicy2));
  winrt::com_ptr<INetFwRules> rules;
  winrt::check_hresult(policy->get_Rules(rules.put()));
  return rules;
}

bool RuleMatches(INetFwRules* rules, const wchar_t* name, const std::filesystem::path& program, uint16_t port) {
  winrt::com_ptr<INetFwRule> rule;
  if (FAILED(rules->Item(Bstr(name).Get(), rule.put())) || !rule) {
    return false;
  }
  BSTR text = nullptr;
  rule->get_ApplicationName(&text);
  const auto application = Read(text);
  text = nullptr;
  rule->get_LocalPorts(&text);
  const auto ports = Read(text);
  VARIANT_BOOL enabled = VARIANT_FALSE;
  rule->get_Enabled(&enabled);
  return enabled == VARIANT_TRUE && StringUtil::EqualsIgnoreCase(application, program.wstring()) && ports == PortRangeText(port);
}

}// namespace

std::optional<Crypto::KeyPair> LoadOrCreateMachineKey(const std::filesystem::path& file, bool& created) {
  created = false;
  if (const auto stored = ReadFile(file)) {
    DATA_BLOB in {static_cast<DWORD>(stored->size()), const_cast<BYTE*>(stored->data())};
    DATA_BLOB entropy {sizeof(Entropy) - 1, reinterpret_cast<BYTE*>(const_cast<char*>(Entropy))};
    DATA_BLOB out {};
    if (CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
      std::optional<Crypto::KeyPair> pair;
      if (out.cbData == 32) {
        Key32 secret {};
        std::memcpy(secret.data(), out.pbData, 32);
        pair = Crypto::KeyPairFromSecret(secret);
        Crypto::Wipe(secret.data(), secret.size());
      }
      SecureZeroMemory(out.pbData, out.cbData);
      LocalFree(out.pbData);
      if (pair) {
        return pair;
      }
    }
    // Unreadable (another user's, or damaged): a new key. Links made with
    // the old one show as unlinked on the other side.
    Log::Warning("Streams: this computer's key couldn't be read ({}); making a new one, so existing links must be made again",
      GetLastError());
  }
  auto pair = Crypto::NewKeyPair();
  DATA_BLOB in {32, pair.mSecret.data()};
  DATA_BLOB entropy {sizeof(Entropy) - 1, reinterpret_cast<BYTE*>(const_cast<char*>(Entropy))};
  DATA_BLOB out {};
  if (!CryptProtectData(&in, L"Open Desktop VR streams", &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
    Log::Warning("Streams: couldn't protect this computer's key ({})", GetLastError());
    return std::nullopt;
  }
  const std::string bytes(reinterpret_cast<const char*>(out.pbData), out.cbData);
  LocalFree(out.pbData);
  if (FileUtil::WriteAtomic(file, bytes).mOutcome == FileUtil::WriteOutcome::Failed) {
    Log::Warning("Streams: couldn't save this computer's key");
    return std::nullopt;
  }
  created = true;
  return pair;
}

std::wstring ComputerName() {
  wchar_t name[256] {};
  DWORD size = 256;
  if (GetComputerNameExW(ComputerNameDnsHostname, name, &size) && size > 0) {
    return std::wstring(name, size);
  }
  size = 256;
  if (GetComputerNameW(name, &size)) {
    return std::wstring(name, size);
  }
  return L"this computer";
}

namespace Firewall {

bool RulesPresent(const std::filesystem::path& program, uint16_t port) noexcept {
  try {
    const auto rules = Rules();
    return RuleMatches(rules.get(), TcpRuleName, program, port) && RuleMatches(rules.get(), UdpRuleName, program, port);
  } catch (...) {
    return false;
  }
}

long AddRules(const std::filesystem::path& program, uint16_t port) noexcept {
  try {
    RemoveRules();
    const auto rules = Rules();
    for (const auto protocol: {NET_FW_IP_PROTOCOL_TCP, NET_FW_IP_PROTOCOL_UDP}) {
      const bool tcp = protocol == NET_FW_IP_PROTOCOL_TCP;
      auto rule = winrt::create_instance<INetFwRule>(__uuidof(NetFwRule));
      winrt::check_hresult(rule->put_Name(Bstr(tcp ? TcpRuleName : UdpRuleName).Get()));
      winrt::check_hresult(rule->put_Description(
        Bstr(L"Lets another computer of yours on your home network stream a window to Open Desktop VR (Add a stream...).").Get()));
      winrt::check_hresult(rule->put_ApplicationName(Bstr(program.wstring()).Get()));
      winrt::check_hresult(rule->put_Protocol(protocol));
      winrt::check_hresult(rule->put_LocalPorts(Bstr(PortRangeText(port)).Get()));
      winrt::check_hresult(rule->put_Direction(NET_FW_RULE_DIR_IN));
      winrt::check_hresult(rule->put_Action(NET_FW_ACTION_ALLOW));
      winrt::check_hresult(rule->put_Profiles(NET_FW_PROFILE2_PRIVATE));
      winrt::check_hresult(rule->put_RemoteAddresses(Bstr(L"LocalSubnet").Get()));
      winrt::check_hresult(rule->put_Grouping(Bstr(L"Open Desktop VR").Get()));
      winrt::check_hresult(rule->put_Enabled(VARIANT_TRUE));
      winrt::check_hresult(rules->Add(rule.get()));
    }
    return S_OK;
  } catch (const winrt::hresult_error& error) {
    return error.code();
  } catch (...) {
    return E_FAIL;
  }
}

bool AnyRule() noexcept {
  try {
    const auto rules = Rules();
    for (const auto* name: {TcpRuleName, UdpRuleName}) {
      winrt::com_ptr<INetFwRule> rule;
      if (SUCCEEDED(rules->Item(Bstr(name).Get(), rule.put())) && rule) {
        return true;
      }
    }
    return false;
  } catch (...) {
    return false;
  }
}

long RemoveRules() noexcept {
  try {
    const auto rules = Rules();
    for (const auto* name: {TcpRuleName, UdpRuleName}) {
      // Remove takes the first with the name: repeat until none is left
      for (int i = 0; i < 16; ++i) {
        winrt::com_ptr<INetFwRule> rule;
        if (FAILED(rules->Item(Bstr(name).Get(), rule.put())) || !rule) {
          break;
        }
        winrt::check_hresult(rules->Remove(Bstr(name).Get()));
      }
    }
    return S_OK;
  } catch (const winrt::hresult_error& error) {
    return error.code();
  } catch (...) {
    return E_FAIL;
  }
}

Facts ReadFacts(const std::filesystem::path& program) noexcept {
  Facts facts;
  try {
    auto policy = winrt::create_instance<INetFwPolicy2>(__uuidof(NetFwPolicy2));
    VARIANT_BOOL on = VARIANT_FALSE;
    if (SUCCEEDED(policy->get_FirewallEnabled(NET_FW_PROFILE2_DOMAIN, &on))) {
      facts.mOnDomain = on == VARIANT_TRUE;
    }
    if (SUCCEEDED(policy->get_FirewallEnabled(NET_FW_PROFILE2_PRIVATE, &on))) {
      facts.mOnPrivate = on == VARIANT_TRUE;
    }
    if (SUCCEEDED(policy->get_FirewallEnabled(NET_FW_PROFILE2_PUBLIC, &on))) {
      facts.mOnPublic = on == VARIANT_TRUE;
    }
    policy->get_CurrentProfileTypes(&facts.mCurrentProfiles);
    winrt::com_ptr<INetFwRules> rules;
    winrt::check_hresult(policy->get_Rules(rules.put()));
    winrt::com_ptr<IUnknown> unknown;
    winrt::check_hresult(rules->get__NewEnum(unknown.put()));
    winrt::com_ptr<IEnumVARIANT> items;
    winrt::check_hresult(unknown->QueryInterface(IID_PPV_ARGS(items.put())));
    const auto fileName = program.filename().wstring();
    const auto expand = [](const std::wstring& text) {
      wchar_t expanded[1024] {};
      const DWORD length = ExpandEnvironmentStringsW(text.c_str(), expanded, static_cast<DWORD>(std::size(expanded)));
      return length > 0 && length <= std::size(expanded) ? std::wstring(expanded) : text;
    };
    // A computer has hundreds of rules; a bound keeps a broken enumerator finite
    for (int i = 0; i < 100'000; ++i) {
      VARIANT item;
      VariantInit(&item);
      ULONG fetched = 0;
      if (items->Next(1, &item, &fetched) != S_OK || fetched == 0) {
        break;
      }
      winrt::com_ptr<INetFwRule> rule;
      if (item.vt == VT_DISPATCH && item.pdispVal) {
        item.pdispVal->QueryInterface(IID_PPV_ARGS(rule.put()));
      }
      VariantClear(&item);
      if (!rule) {
        continue;
      }
      BSTR text = nullptr;
      rule->get_Name(&text);
      const auto name = Read(text);
      text = nullptr;
      rule->get_ApplicationName(&text);
      const auto application = expand(Read(text));
      const bool ours = name == TcpRuleName || name == UdpRuleName;
      const bool thisProgram = !application.empty() && StringUtil::EqualsIgnoreCase(application, program.wstring());
      const bool sameName = !application.empty() && !fileName.empty()
        && StringUtil::EqualsIgnoreCase(StringUtil::FileNamePart(application), fileName);
      if (!ours && !thisProgram && !sameName) {
        continue;
      }
      RuleFacts entry;
      entry.mName = name;
      entry.mApplication = application;
      entry.mThisProgram = thisProgram;
      VARIANT_BOOL enabled = VARIANT_FALSE;
      rule->get_Enabled(&enabled);
      entry.mEnabled = enabled == VARIANT_TRUE;
      NET_FW_RULE_DIRECTION direction = NET_FW_RULE_DIR_IN;
      rule->get_Direction(&direction);
      entry.mInbound = direction == NET_FW_RULE_DIR_IN;
      NET_FW_ACTION action = NET_FW_ACTION_BLOCK;
      rule->get_Action(&action);
      entry.mAllow = action == NET_FW_ACTION_ALLOW;
      rule->get_Protocol(&entry.mProtocol);
      text = nullptr;
      rule->get_LocalPorts(&text);
      entry.mLocalPorts = Read(text);
      text = nullptr;
      rule->get_RemoteAddresses(&text);
      entry.mRemoteAddresses = Read(text);
      rule->get_Profiles(&entry.mProfiles);
      facts.mRules.push_back(std::move(entry));
    }
  } catch (const winrt::hresult_error& error) {
    facts.mError = std::format(L"{:08x}: {}", static_cast<uint32_t>(error.code().value), std::wstring_view {error.message()});
  } catch (...) {
    facts.mError = L"unexpected error";
  }
  return facts;
}

std::optional<unsigned long> RunElevated(const std::filesystem::path& program, const std::wstring& arguments) {
  SHELLEXECUTEINFOW info {};
  info.cbSize = sizeof(info);
  info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
  info.lpVerb = L"runas";
  const auto file = program.wstring();
  info.lpFile = file.c_str();
  info.lpParameters = arguments.c_str();
  info.nShow = SW_HIDE;
  if (!ShellExecuteExW(&info) || !info.hProcess) {
    Log::Info("Streams: the administrator step didn't run ({})", GetLastError());
    return std::nullopt;
  }
  WaitForSingleObject(info.hProcess, 60'000);
  DWORD code = 1;
  GetExitCodeProcess(info.hProcess, &code);
  CloseHandle(info.hProcess);
  return code;
}

}// namespace Firewall
}// namespace OpenDesktopVR::Streams
