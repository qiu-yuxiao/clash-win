// T07 内核生命周期 · Sidecar 模式 + 重启恢复 + 热应用
// 对照源：ClashVerge src-tauri/src/core/manager/{mod,state,lifecycle,config}.rs
#include "core/core_manager.h"

#include <windows.h>
#include <tlhelp32.h>

#include "clashwin/config/constants.h"
#include "config/config.h"
#include "config/proxy_head_state.h"
#include "core/connection_stale.h"
#include "core/monitor.h"
#include "core/service_mode.h"
#include "clashwin/core/core_updater.h"
#include "enhance/enhance.h"
#include "events/event_bus.h"
#include "mihomo/service_ipc.h"
#include "system/service_runner.h"
#include "system/sysproxy.h"
#include "system/tray.h"
#include "util/dirs.h"
#include "util/log.h"
#include "util/node.h"
#include "util/str_utils.h"
#include "util/utf.h"
#include "yaml-cpp/yaml.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>

namespace clashwin::core {

namespace fs = std::filesystem;
using clashwin::mihomo::BaseConfig;
using clashwin::mihomo::MihomoClient;
using clashwin::mihomo::ProxyItem;

namespace {

// 进程环境缺省变量解析（← state.rs:39-41 std::env::var unwrap_or）
std::string env_or_default(const char* name, const char* def) {
  char buf[256];
  size_t n = 0;
  if (!getenv_s(&n, buf, sizeof(buf), name) && n > 0) return buf;
  return def;
}

// 构造 Windows 环境块：当前环境 + 覆写三个 Go 变量（对齐 tauri .env() 叠加语义）。
// 注意：CreateProcessW 要求环境块按变量名（不区分大小写）字母序排列，否则行为未定义
// （实测可致 ERROR_INVALID_PARAMETER 87）。
}  // namespace

// （公开函数，见 core_manager.h）
std::wstring build_sidecar_env_block(const SidecarLaunch& s) {
  std::vector<std::wstring> entries;
  // 1) 复制当前环境（跳过同名三变量，下方统一以新值覆盖）
  LPWCH envs = ::GetEnvironmentStringsW();
  if (envs) {
    for (LPWCH p = envs; *p;) {
      std::wstring entry(p);
      bool is_go = false;
      for (const wchar_t* key : {L"GOMEMLIMIT", L"GOGC", L"GOMAXPROCS"}) {
        size_t l = wcslen(key);
        if (entry.size() > l && entry.compare(0, l, key) == 0 && entry[l] == L'=') {
          is_go = true;
          break;
        }
      }
      // "=" 开头的保留项（驱动器当前目录设置）传入 lpEnvironment 会触发
      // ERROR_INVALID_PARAMETER(87)，构造自定义环境块时必须剔除
      // 先取长度再移动：move 后 entry.size() 未指定（实测 0），曾致环境块步进错位
      const size_t entry_len = entry.size();
      if (!is_go && !entry.empty() && entry[0] != L'=') entries.push_back(std::move(entry));
      p += entry_len + 1;
    }
    ::FreeEnvironmentStringsW(envs);
  }
  // 2) 追加 Go 三变量（utf16 转换失败丢弃该项）
  auto append_env = [&entries](const char* key, const std::string& value) {
    auto k = utf::utf8_to_utf16(key);
    auto v = utf::utf8_to_utf16(value);
    if (k.empty() || v.empty()) return;
    entries.push_back(k + L"=" + v);
  };
  append_env("GOMEMLIMIT", s.go_memlimit);
  append_env("GOGC", s.go_gc);
  append_env("GOMAXPROCS", s.go_maxprocs);
  // 3) 按名排序（不区分大小写，MSDN 要求）后拼接
  std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
    auto key_of = [](const std::wstring& e) {
      size_t eq = e.find(L'=');
      std::wstring k = e.substr(0, eq == std::wstring::npos ? e.size() : eq);
      std::transform(k.begin(), k.end(), k.begin(), ::towlower);
      return k;
    };
    return key_of(a) < key_of(b);
  });
  std::wstring block;
  for (const auto& e : entries) {
    block.append(e);
    block.push_back(L'\0');
  }
  if (block.empty()) block.push_back(L'\0');
  block.push_back(L'\0');
  return block;
}

// 日志消费线程（← state.rs:89-119：stdout=Info / stderr=Warn；终止行 + code==0 清日志语义
// 以文件追加 + 终止标记实现）。thread_count 传入 1/2，线程自己从共享计数认领管道。
namespace {

void log_consumer_thread(HANDLE read_end, std::wstring log_path,
                         std::shared_ptr<std::atomic<bool>> run_flag) {
  std::string leftover;
  // 打开日志文件（共享写追加；两个线程各持句柄，OS 保证追加原子性足够）
  while (run_flag && run_flag->load(std::memory_order_acquire)) {
    char buf[4096];
    DWORD got = 0;
    if (!::ReadFile(read_end, buf, sizeof(buf), &got, nullptr) || got == 0) break;
    leftover.append(buf, got);
    size_t pos;
    while ((pos = leftover.find('\n')) != std::string::npos) {
      std::string line = leftover.substr(0, pos);
      leftover.erase(0, pos + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty()) continue;
      // BUG-415 / BUG-416：Sidecar 内核日志直喂 CoreMonitor 增量观测（零锁快路径过滤）
      CoreMonitor::record_kernel_log_line(line);
      std::ofstream f(log_path, std::ios::binary | std::ios::app);
      if (f.is_open()) {
        f << line << "\n";
      }
      CWLOG_INFO(line.c_str());
    }
  }
  if (!leftover.empty()) {
    if (leftover.back() == '\r') leftover.pop_back();
    if (!leftover.empty()) {
      CoreMonitor::record_kernel_log_line(leftover);
      std::ofstream f(log_path, std::ios::binary | std::ios::app);
      if (f.is_open()) f << leftover << "\n";
    }
  }
  ::CloseHandle(read_end);
}

}  // namespace

const char* to_string(RunningMode mode) {
  switch (mode) {
    case RunningMode::Service: return "Service";
    case RunningMode::Sidecar: return "Sidecar";
    case RunningMode::NotRunning: return "NotRunning";
  }
  return "NotRunning";
}

std::wstring locate_core_path() {
  // ← state.rs:36-37 / service.rs:216-228 / BUG-319：
  // 优先校验热升级内核 <home>\cores\win-mihomo.exe 的 PE64 完整性（损坏则清理回退，I/O 暂忙则保留文件回退）
  if (auto custom = CoreUpdater::resolve_usable_custom_core(util::dirs::cores_dir())) {
    return *custom;
  }
  // 兜底 exe 同级 sidecar（← current_exe().with_file_name("win-mihomo.exe")）
  std::wstring sidecar = util::dirs::sidecar_core_path();
  if (fs::exists(sidecar)) return sidecar;
  // 开发/测试布局兜底（copy_resources 落位 <exe>\sidecar\win-mihomo.exe）
  wchar_t self[MAX_PATH];
  if (::GetModuleFileNameW(nullptr, self, MAX_PATH) > 0) {
    std::wstring dev = (fs::path(self).parent_path() / L"sidecar\\win-mihomo.exe").wstring();
    if (fs::exists(dev)) return dev;
  }
  return {};
}

namespace {

// ★ 内核缺失时运行时自愈（← Mini 由 Tauri sidecar 随包保证内核始终存在；
//   Clash Win 是原生程序，内核经由安装包 / 运行时下载交付。
//   当安装包未含内核或内核被清除时，这里从 GitHub 自动下载并校验，
//   等价于 Mini 的「内核始终可用」保证，避免空节点表）。
// 注意：恢复期间内核必然未运行，故用 no-op 的 CoreOps 临时接管，
// 避免 start_core_upgrade 在解压失败时回调 CoreManager::start_auto()
// 重入 lifecycle_ 锁造成死锁；结束后复位，保证手动内核升级语义不受影响。
Result<void> try_recover_core() {
  auto& updater = CoreUpdater::instance();
  CoreOps noop;
  noop.stop = []() -> Result<void> { return Result<void>::ok(); };
  noop.start = []() -> Result<void> { return Result<void>::ok(); };
  noop.wait_cores_exit = [](uint32_t) -> bool { return true; };
  updater.set_lifecycle_ops(noop);

  CWLOG_WARN("core binary missing; attempting runtime recovery (download win-mihomo from GitHub)");
  auto rel = updater.check_latest_release();
  if (rel.is_err()) {
    updater.reset_lifecycle_ops();
    CWLOG_WARN("core recovery: check_latest_release failed: " + rel.error().message);
    return Result<void>::err(rel.error());
  }
  auto up = updater.start_core_upgrade(rel.value());
  updater.reset_lifecycle_ops();
  if (up.is_err()) {
    CWLOG_WARN("core recovery: start_core_upgrade failed: " + up.error().message);
  }
  return up;
}

}  // namespace

std::wstring build_sidecar_command_line(const SidecarLaunch& s) {
  // ← state.rs:56-79 参数顺序：-d <dir> -f <file> -ext-ctl-pipe <pipe>
  std::wstring cmd = L"\"" + s.core_path + L"\"";
  cmd += L" -d \"" + s.config_dir + L"\"";
  cmd += L" -f \"" + s.config_file + L"\"";
  cmd += L" -ext-ctl-pipe " + s.ipc_pipe;
  return cmd;
}

SidecarLaunch make_sidecar_launch(const std::wstring& core_path, const std::wstring& config_dir,
                                  const std::wstring& config_file, const std::wstring& ipc_pipe) {
  SidecarLaunch s;
  s.core_path = core_path;
  s.config_dir = config_dir;
  s.config_file = config_file;
  s.ipc_pipe = ipc_pipe;
  s.go_memlimit = env_or_default("GOMEMLIMIT", consts::kGoMemLimitDefault);
  s.go_gc = env_or_default("GOGC", consts::kGoGcDefault);
  s.go_maxprocs = env_or_default("GOMAXPROCS", consts::kGoMaxProcsDefault);
  return s;
}

std::vector<uint32_t> select_stale_core_pids(const std::vector<ProcInfo>& procs,
                                             const std::set<uint32_t>& exclude_pids,
                                             const std::vector<std::wstring>& scope_dirs) {
  std::vector<uint32_t> out;
  for (const auto& p : procs) {
    if (exclude_pids.count(p.pid)) continue;                          // 自身托管的不杀
    if (p.name.find(consts::kCoreProcessToken) == std::wstring::npos) continue;  // 同名才杀
    if (!p.path_ok || p.path.empty()) continue;                       // 路径无法查询 → 跳过
    bool in_scope = false;
    for (const auto& dir : scope_dirs) {
      // 大小写不敏感前缀匹配（Windows 路径语义），且要求目录边界完整
      auto norm = [](std::wstring v) {
        std::transform(v.begin(), v.end(), v.begin(), ::towlower);
        while (!v.empty() && v.back() == L'\\') v.pop_back();
        return v;
      };
      std::wstring nd = norm(dir);
      std::wstring np = norm(p.path);
      if (nd.empty()) continue;
      if (np.size() > nd.size() && np.compare(0, nd.size(), nd) == 0 && np[nd.size()] == L'\\') {
        in_scope = true;
        break;
      }
    }
    if (!in_scope) continue;  // 用户实机内核在作用域外 → 绝不触碰
    out.push_back(p.pid);
  }
  return out;
}

std::vector<ProcInfo> enumerate_all_processes() {
  std::vector<ProcInfo> out;
  HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return out;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  if (::Process32FirstW(snap, &pe)) {
    do {
      ProcInfo info;
      info.pid = pe.th32ProcessID;
      info.name = pe.szExeFile;
      if (info.name.find(consts::kCoreProcessToken) != std::wstring::npos) {
        // BUG-331: 仅请求 PROCESS_QUERY_LIMITED_INFORMATION，使非提权进程也能识别出
        // Session 0 SYSTEM 服务持有的本应用作用域 win-mihomo.exe 路径！
        HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, info.pid);
        if (h) {
          wchar_t path[MAX_PATH] = {};
          DWORD len = MAX_PATH;
          if (::QueryFullProcessImageNameW(h, 0, path, &len) && len > 0) {
            info.path = path;
            info.path_ok = true;
          }
          ::CloseHandle(h);
        }
        out.push_back(std::move(info));
      }
    } while (::Process32NextW(snap, &pe));
  }
  ::CloseHandle(snap);
  return out;
}

namespace {

enum class TerminateOutcome {
  Killed,
  AlreadyExited,
  AccessDenied,
  Failed,
};

TerminateOutcome terminate_pid(uint32_t pid) {
  HANDLE h = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
  if (!h) {
    const DWORD gle = ::GetLastError();
    if (gle == ERROR_ACCESS_DENIED) return TerminateOutcome::AccessDenied;
    if (gle == ERROR_INVALID_PARAMETER) return TerminateOutcome::AlreadyExited;
    return TerminateOutcome::Failed;
  }
  BOOL ok = ::TerminateProcess(h, 1);
  const DWORD term_gle = ok ? 0 : ::GetLastError();
  if (ok) ::WaitForSingleObject(h, 3000);
  ::CloseHandle(h);
  if (ok) return TerminateOutcome::Killed;
  if (term_gle == ERROR_ACCESS_DENIED) return TerminateOutcome::AccessDenied;
  return TerminateOutcome::Failed;
}

// TerminateProcess 打不开时的兜底（对照任务卡 "toolhelp32 枚举 + taskkill"）
void taskkill_pid(uint32_t pid) {
  std::wstring cmd = L"taskkill.exe /F /T /PID " + std::to_wstring(pid);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &si, &pi)) {
    ::WaitForSingleObject(pi.hProcess, 3000);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
  }
}
}  // namespace

std::vector<uint32_t> kill_all_mini_cores(const std::set<uint32_t>& exclude_pids) {
  std::vector<std::wstring> scope = {util::dirs::cores_dir(), util::dirs::exe_dir()};
  auto procs = enumerate_all_processes();
  auto targets = select_stale_core_pids(procs, exclude_pids, scope);
  std::vector<uint32_t> killed;
  for (uint32_t pid : targets) {
    const auto res = terminate_pid(pid);
    if (res == TerminateOutcome::Killed) {
      killed.push_back(pid);
      CWLOG_WARN("killed leftover win-mihomo pid=" + std::to_string(pid));
    } else if (res == TerminateOutcome::AccessDenied) {
      // BUG-331: SYSTEM/提权内核对普通用户拒绝 PROCESS_TERMINATE，非提权 taskkill.exe 同样必败且白等 3s；
      // 跳过无意义的 taskkill 子进程，交由 service_ipc::clash_stop 通道处理。
      CWLOG_WARN("skip futile taskkill fallback for elevated/service win-mihomo pid=" +
                 std::to_string(pid) + " (ERROR_ACCESS_DENIED)");
    } else if (res == TerminateOutcome::Failed) {
      taskkill_pid(pid);
      killed.push_back(pid);
      CWLOG_WARN("taskkill fallback for win-mihomo pid=" + std::to_string(pid));
    }
  }
  return killed;
}

// ---------- ICoreApiClient 适配 ----------
Result<BaseConfig> CoreApiClientAdapter::get_base_config() { return client_->get_base_config(); }

Result<ProxyItem> CoreApiClientAdapter::get_group_by_name(const std::string& name) {
  return client_->get_group_by_name(name);
}

Result<void> CoreApiClientAdapter::select_node_for_group(const std::string& group,
                                                         const std::string& node) {
  return client_->select_node_for_group(group, node);
}

Result<void> CoreApiClientAdapter::reload_config(bool force, const std::string& config_path) {
  return client_->reload_config(force, config_path);
}

int CoreApiClientAdapter::close_excluded_connections(const std::string& filter_text) {
  if (!client_) return 0;
  return close_excluded_proxy_connections(*client_, filter_text);
}

// ---------- 恢复语义 ----------
bool is_builtin_outbound(const std::string& name) {
  return name == "DIRECT" || name == "REJECT" || name == "REJECT-DROP" || name == "PASS" ||
         name == "COMPATIBLE";
}

std::string extract_filter_text(const nlohmann::json& state, const std::string& uid) {
  if (!state.is_object() || !state.contains(uid)) return {};
  const auto& g = state[uid];
  if (!g.is_object() || !g.contains("PROXY")) return {};
  const auto& p = g["PROXY"];
  if (!p.is_object() || !p.contains("filterText")) return {};
  const auto& v = p["filterText"];
  if (!v.is_string()) return {};
  std::string s = v.get<std::string>();
  // trim + lowercase（← lifecycle.rs:437-440）
  auto is_space = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  size_t b = 0, e = s.size();
  while (b < e && is_space(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && is_space(static_cast<unsigned char>(s[e - 1]))) --e;
  s = s.substr(b, e - b);
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(::tolower(c));
  });
  return s;
}

std::string read_filter_text_lower() {
  try {
    auto state = clashwin::config::proxy_head_state::load();
    const auto& current = clashwin::config::Config::instance().profiles().latest_arc()->current;
    if (!current.has_value()) return {};
    return extract_filter_text(state, *current);
  } catch (...) {
    return {};
  }
}

std::string pick_subset_fallback_node(
    const std::vector<std::string>& all, const std::string& filter_text,
    const std::function<bool(const std::string&)>& is_valid,
    const std::function<bool(const std::string&)>& is_verified) {
  auto valid_fn = is_valid ? is_valid
                           : std::function<bool(const std::string&)>(
                                 [](const std::string& n) {
                                   return !n.empty() && !is_builtin_outbound(n) &&
                                          !util::is_dummy_node(n) &&
                                          !util::is_confirmed_fake_node(n);
                                 });
  auto verified_fn = is_verified ? is_verified
                                 : std::function<bool(const std::string&)>(
                                       [](const std::string& n) {
                                         return util::is_verified_true_node(n);
                                       });
  return util::pick_subset_fallback_node(all, filter_text, valid_fn, verified_fn)
      .value_or(std::string());
}

std::string pick_fallback_node(const std::vector<std::string>& all,
                               const std::string& filter_lower) {
  return pick_subset_fallback_node(
      all, filter_lower,
      [](const std::string& n) {
        return !n.empty() && !is_builtin_outbound(n) &&
               !clashwin::util::is_dummy_node(n) &&
               !clashwin::util::is_confirmed_fake_node(n);
      },
      [](const std::string& n) {
        return clashwin::util::is_verified_true_node(n);
      });
}

std::string select_fallback_in_subset(ICoreApiClient& api, const std::string& filter_lower) {
  auto group = api.get_group_by_name("PROXY");
  if (group.is_err() || !group.value().all.has_value()) return {};
  auto fb = pick_fallback_node(*group.value().all, filter_lower);
  if (fb.empty()) return {};
  auto sel = api.select_node_for_group("PROXY", fb);
  if (sel.is_err()) {
    CWLOG_WARN("PROXY fallback select failed: " + sel.error().message);
    return {};
  }
  CWLOG_INFO("PROXY fallback node selected: " + fb);
  return fb;
}

// ---------- CoreManager ----------
CoreManager::CoreManager() = default;

CoreManager::~CoreManager() {
  if (alive_flag_) {
    alive_flag_->store(false, std::memory_order_release);
  }
  selection_ensure_epoch_.fetch_add(1, std::memory_order_acq_rel);
  // 析构兜底：不主动杀进程（生产由退出序列负责），回收日志线程并关闭子进程句柄
  join_log_threads_locked();
  if (child_) {
    ::CloseHandle(child_);
    child_ = nullptr;
  }
}

void CoreManager::join_log_threads_locked() {
  std::shared_ptr<std::atomic<bool>> run;
  std::vector<std::thread> threads;
  {
    std::lock_guard<std::mutex> lk(log_threads_mu_);
    run = std::move(log_run_);
    threads.swap(log_threads_);
  }
  if (run) {
    run->store(false, std::memory_order_release);
  }
  for (auto& th : threads) {
    if (th.joinable()) {
      // 若子进程或其继承句柄仍未关闭管道写端，取消同步 ReadFile 阻塞确保安全 join
      ::CancelSynchronousIo(static_cast<HANDLE>(th.native_handle()));
      th.join();
    }
  }
}

CoreManager& CoreManager::instance() {
  static CoreManager m;
  return m;
}

RunningMode CoreManager::running_mode() const { return mode_.load(std::memory_order_acquire); }

bool CoreManager::is_in_service_mode() const {
  return mode_.load(std::memory_order_acquire) == RunningMode::Service;
}

void CoreManager::set_proc_enumerator_for_test(ProcEnumerator fn) {
  std::lock_guard<std::mutex> lk(test_hooks_mu_);
  proc_enumerator_ = std::move(fn);
}

void CoreManager::reset_proc_enumerator_for_test() {
  std::lock_guard<std::mutex> lk(test_hooks_mu_);
  proc_enumerator_ = nullptr;
}

void CoreManager::set_start_auto_test_hooks(StartAutoTestHooks hooks) {
  std::lock_guard<std::mutex> lk(test_hooks_mu_);
  start_auto_test_hooks_ = std::move(hooks);
}

void CoreManager::reset_start_auto_test_hooks() {
  std::lock_guard<std::mutex> lk(test_hooks_mu_);
  start_auto_test_hooks_.reset();
}

bool CoreManager::are_win_cores_running() const {
  ProcEnumerator enum_fn;
  {
    std::lock_guard<std::mutex> lk(test_hooks_mu_);
    enum_fn = proc_enumerator_;
  }
  const auto procs = enum_fn ? enum_fn() : enumerate_all_processes();
  const std::set<uint32_t> exclude = {::GetCurrentProcessId()};
  const std::vector<std::wstring> scope = {util::dirs::cores_dir(), util::dirs::exe_dir()};
  return !select_stale_core_pids(procs, exclude, scope).empty();
}

bool CoreManager::wait_for_win_cores_exit(uint32_t max_wait_ms) const {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms);
  for (;;) {
    if (!are_win_cores_running()) return true;
    if (std::chrono::steady_clock::now() >= deadline) {
      CWLOG_WARN("wait_for_win_cores_exit timed out after " +
                 std::to_string(max_wait_ms) + "ms; win-mihomo still active");
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

void CoreManager::cleanup_local_state_after_service_stop() {
  abort_pending_selection_ensure();  // BUG-414
  mode_.store(RunningMode::NotRunning, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(log_threads_mu_);
    if (log_run_) {
      log_run_->store(false, std::memory_order_release);
    }
  }
  if (lifecycle_owner_.load(std::memory_order_acquire) ==
      std::this_thread::get_id()) {
    pid_ = 0;
    return;
  }
  std::unique_lock<std::mutex> lk(lifecycle_, std::try_to_lock);
  if (lk.owns_lock()) {
    lifecycle_owner_.store(std::this_thread::get_id(),
                           std::memory_order_release);
    pid_ = 0;
    lifecycle_owner_.store(std::thread::id{}, std::memory_order_release);
  }
}

namespace {

void disable_tun_in_runtime_yaml(const std::wstring& config_file) {
  if (config_file.empty()) return;
  try {
    std::ifstream fin(config_file, std::ios::binary);
    if (!fin.is_open()) return;
    std::string content((std::istreambuf_iterator<char>(fin)),
                        std::istreambuf_iterator<char>());
    fin.close();
    YAML::Node root = YAML::Load(content);
    if (root && root.IsMap() && root["tun"] && root["tun"].IsMap()) {
      root["tun"]["enable"] = false;
      YAML::Emitter em;
      em << root;
      if (em.good()) {
        std::ofstream fout(config_file, std::ios::binary | std::ios::trunc);
        if (fout.is_open()) {
          fout << em.c_str() << "\n";
        }
      }
    }
  } catch (...) {
  }
}

}  // namespace

void CoreManager::fallback_to_system_proxy(bool persist_to_disk) {
  auto& verge_draft = config::Config::instance().verge();
  auto current = verge_draft.latest_arc();
  const std::optional<bool> orig_tun = current ? current->enable_tun_mode : std::nullopt;
  const std::optional<bool> orig_sys = current ? current->enable_system_proxy : std::nullopt;

  if (!persist_to_disk) {
    if (!config::IVerge::has_temp_tun_fallback()) {
      config::IVerge::enter_temp_tun_fallback(orig_tun, orig_sys);
    }
  } else {
    config::IVerge::clear_temp_tun_fallback();
  }

  verge_draft.edit_draft([](config::IVerge& d) {
    d.enable_tun_mode = false;
    d.enable_system_proxy = true;
  });
  verge_draft.apply();

  if (persist_to_disk) {
    if (auto sv = verge_draft.data_arc()->save_file(); sv.is_err()) {
      CWLOG_WARN("fallback_to_system_proxy: save verge.yaml failed: " + sv.error().message);
    }
  }

  uint16_t clash_port = 0;
  if (auto arc = config::Config::instance().clash().latest_arc()) {
    try {
      const auto& m = arc->mapping();
      if (m.IsMap() && m["mixed-port"]) {
        clash_port = static_cast<uint16_t>(m["mixed-port"].as<int>());
      }
    } catch (...) {
      clash_port = 0;
    }
  }
  if (auto updated = verge_draft.latest_arc()) {
    auto view = system::make_verge_view(*updated, clash_port, config::consts::kSingletonPort);
    auto& sysopt = system::Sysopt::instance();
    if (sysopt.access() != nullptr) {
      auto sr = sysopt.update_sysproxy(view);
      if (sr.is_err()) {
        CWLOG_WARN("fallback_to_system_proxy: update_sysproxy failed: " + sr.error().message);
      }
      sysopt.refresh_guard(view);
    }
  }
  system::Tray::sync_from_verge(false, true);
  events::EventBus::refresh_verge();
}

void CoreManager::notify(const char* status, const std::string& message) {
  if (notifier_) {
    notifier_(status, message);
  } else {
    CWLOG_WARN(std::string("[notice:") + status + "] " + message);
  }
}

bool CoreManager::sidecar_alive() const {
  if (!child_) return false;
  return ::WaitForSingleObject(child_, 0) == WAIT_TIMEOUT;
}

bool CoreManager::core_alive() const {
  if (mode_.load() != RunningMode::Service) return sidecar_alive();
  // 服务模式：内核是 SCM 服务的子进程，本进程没有 child_ 句柄，
  // 只能问服务 /status 的 core_pid（null = 未运行）。
  mihomo::ServiceIpc ipc;
  if (!ipc.connect().is_ok()) return false;
  auto st = ipc.get_status();
  if (!st.is_ok() || !st.value().is_object()) return false;
  const auto& d = st.value();
  if (!d.contains("core_pid")) return false;
  if (d["core_pid"].is_number()) return d["core_pid"].get<long long>() != 0;
  return false;
}

bool CoreManager::should_expect_core_pipe_alive() const {
  if (is_exiting()) return false;
  if (running_mode() == RunningMode::NotRunning) return false;
  if (is_config_update_in_progress()) return false;
  if (lifecycle_owner_.load(std::memory_order_acquire) ==
      std::this_thread::get_id()) {
    return false;
  }
  std::unique_lock<std::mutex> lk(lifecycle_, std::try_to_lock);
  return lk.owns_lock();
}

bool CoreManager::reconcile_running_mode_if_needed_with(
    const ReconcileProbe& probe) {
  if (is_exiting() ||
      mode_.load(std::memory_order_acquire) != RunningMode::NotRunning ||
      is_config_update_in_progress()) {
    return false;
  }
  {
    std::unique_lock<std::mutex> lk(lifecycle_, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    if (sidecar_alive()) return false;
    if (!probe.service_ipc_present || !probe.service_ipc_present()) return false;
    if (!probe.mihomo_pipe_present || !probe.mihomo_pipe_present()) return false;
  }
  // 锁外执行 2s API 探活，避免持 lifecycle_ 跨阻塞 I/O（← lifecycle.rs:582-595）
  if (!probe.api_alive || !probe.api_alive()) return false;

  std::unique_lock<std::mutex> lk(lifecycle_, std::try_to_lock);
  if (!lk.owns_lock()) return false;
  if (is_exiting() ||
      mode_.load(std::memory_order_acquire) != RunningMode::NotRunning ||
      is_config_update_in_progress() || sidecar_alive()) {
    return false;
  }
  mode_.store(RunningMode::Service, std::memory_order_release);
  pid_ = 0;
  CWLOG_INFO("检测到系统服务内核已在线就绪，自动对账恢复运行模式: NotRunning -> Service");
  return true;
}

bool CoreManager::reconcile_running_mode_if_needed() {
  if (is_exiting() ||
      mode_.load(std::memory_order_acquire) != RunningMode::NotRunning ||
      is_config_update_in_progress()) {
    return false;
  }
  std::function<mihomo::MihomoClient*()> api_provider;
  {
    std::lock_guard<std::mutex> hlk(test_hooks_mu_);
    api_provider = api_client_provider_;
  }
  ReconcileProbe probe;
  probe.service_ipc_present = [] {
    return mihomo::ServiceIpc::is_pipe_present();
  };
  probe.mihomo_pipe_present = [] {
    return mihomo::ServiceIpc::is_pipe_present(util::dirs::ipc_path());
  };
  probe.api_alive = [api_provider = std::move(api_provider)] {
    mihomo::MihomoClient* client_ptr = api_provider ? api_provider() : nullptr;
    std::unique_ptr<mihomo::MihomoClient> local_client;
    if (!client_ptr) {
      std::string secret;
      try {
        auto info = config::Config::instance().clash().latest_arc()->mapping();
        if (info["secret"] && info["secret"].IsScalar()) {
          secret = info["secret"].Scalar();
        }
      } catch (...) {
      }
      local_client = std::make_unique<mihomo::MihomoClient>(
          util::dirs::ipc_path(), secret);
      client_ptr = local_client.get();
    }
    return client_ptr->get_base_config(2000).is_ok();
  };
  return reconcile_running_mode_if_needed_with(probe);
}

Result<void> CoreManager::start_sidecar(const std::wstring& config_file,
                                        const std::wstring& ipc_pipe) {
  LifecycleLockGuard lock(*this);
  return start_sidecar_locked(config_file, ipc_pipe);
}

Result<void> CoreManager::start_sidecar_locked(const std::wstring& config_file,
                                               const std::wstring& ipc_pipe) {
  // ← lifecycle.rs:39-47 幂等：已有内核运行时 no-op
  if (mode_.load() != RunningMode::NotRunning) {
    CWLOG_INFO("start_core called while a core is running; treated as no-op");
    return Result<void>::ok();
  }
  if (config_file.empty()) {
    return Result<void>::err({2301, "config file path is empty"});
  }

  // ← state.rs:29 启动前强杀残留（排除自身 pid；此时无子进程）
  std::set<uint32_t> exclude = {::GetCurrentProcessId()};
  kill_all_mini_cores(exclude);

  auto core = locate_core_path();
  if (core.empty()) {
    auto rec = try_recover_core();
    if (rec.is_ok()) core = locate_core_path();
  }
  if (core.empty()) {
    return Result<void>::err({2302, "win-mihomo core not found (cores/ and sidecar both missing)"});
  }

  auto home = util::dirs::app_home_dir();
  std::wstring pipe = ipc_pipe.empty() ? util::dirs::ipc_path() : ipc_pipe;
  auto launch = make_sidecar_launch(core, home, config_file, pipe);
  std::wstring cmd = build_sidecar_command_line(launch);
  CWLOG_INFO("Starting core in sidecar mode: " + utf::utf16_to_utf8(cmd));

  // stdout/stderr 管道（← state.rs:89-119 消费语义）
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
  if (!::CreatePipe(&out_r, &out_w, &sa, 0)) {
    return Result<void>::err({2303, "CreatePipe failed, gle=" + std::to_string(::GetLastError())});
  }
  if (!::CreatePipe(&err_r, &err_w, &sa, 0)) {
    const DWORD gle = ::GetLastError();
    ::CloseHandle(out_r);
    ::CloseHandle(out_w);
    return Result<void>::err({2303, "CreatePipe failed, gle=" + std::to_string(gle)});
  }
  // 父进程端读句柄不可继承
  ::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
  ::SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_SHOWMINNOACTIVE;
  si.hStdOutput = out_w;
  si.hStdError = err_w;
  PROCESS_INFORMATION pi{};
  std::wstring env_block = build_sidecar_env_block(launch);

  if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                        env_block.empty() ? nullptr : env_block.data(), nullptr, &si, &pi)) {
    ::CloseHandle(out_r);
    ::CloseHandle(out_w);
    ::CloseHandle(err_r);
    ::CloseHandle(err_w);
    return Result<void>::err({2304, "CreateProcessW(win-mihomo) failed, gle=" +
                                        std::to_string(::GetLastError())});
  }
  ::CloseHandle(pi.hThread);
  // 父进程关闭写端，使读端在子进程退出后收到 EOF
  ::CloseHandle(out_w);
  ::CloseHandle(err_w);

  child_ = pi.hProcess;
  pid_ = pi.dwProcessId;
  mode_.store(RunningMode::Sidecar);
  CWLOG_INFO("Sidecar started with PID: " + std::to_string(pid_));

  // 日志消费线程（写 logs/sidecar/sidecar_latest.log）
  join_log_threads_locked();
  auto log_dir = util::dirs::sidecar_log_dir();
  std::wstring log_path = log_dir + L"\\sidecar_latest.log";
  auto run_flag = std::make_shared<std::atomic<bool>>(true);
  {
    std::lock_guard<std::mutex> lk(log_threads_mu_);
    log_run_ = run_flag;
    log_threads_.emplace_back([out_r, log_path, run_flag]() {
      log_consumer_thread(out_r, log_path, run_flag);
    });
    log_threads_.emplace_back([err_r, log_path, run_flag]() {
      log_consumer_thread(err_r, log_path, run_flag);
    });
  }
  return Result<void>::ok();
}

Result<void> CoreManager::start_auto(const std::wstring& config_file,
                                     const std::wstring& ipc_pipe) {
  LifecycleLockGuard lock(*this);
  if (mode_.load() != RunningMode::NotRunning) {
    CWLOG_INFO("start_auto called while a core is running; treated as no-op");
    return Result<void>::ok();
  }

  std::optional<StartAutoTestHooks> test_hooks;
  {
    std::lock_guard<std::mutex> hlk(test_hooks_mu_);
    test_hooks = start_auto_test_hooks_;
  }
  auto do_start_service = [&](const std::wstring& cfg) -> Result<void> {
    if (test_hooks.has_value() && test_hooks->start_service_fn) {
      auto r = test_hooks->start_service_fn(cfg);
      if (r.is_ok()) mode_.store(RunningMode::Service);
      return r;
    }
    return start_service_locked(cfg);
  };
  auto do_start_sidecar = [&](const std::wstring& cfg, const std::wstring& pipe) -> Result<void> {
    if (test_hooks.has_value() && test_hooks->start_sidecar_fn) {
      auto r = test_hooks->start_sidecar_fn(cfg, pipe);
      if (r.is_ok()) mode_.store(RunningMode::Sidecar);
      return r;
    }
    return start_sidecar_locked(cfg, pipe);
  };

  bool needs_tun = false;
  if (auto v = config::Config::instance().verge().latest_arc()) {
    needs_tun = v->enable_tun_mode.value_or(false);
  }
  const bool is_admin_user = (test_hooks.has_value() && test_hooks->is_admin_fn)
                                 ? test_hooks->is_admin_fn()
                                 : config::Config::instance().is_admin();
  auto runner = system::get_service_runner();
  const bool service_ready = runner ? runner->is_available() : false;
  auto decision = service_mode::decide_startup_mode(needs_tun, is_admin_user,
                                                    service_ready);
  CWLOG_INFO(std::string("core start decision: needs_tun=") + (needs_tun ? "1" : "0") +
             " is_admin=" + (is_admin_user ? "1" : "0") +
             " service_ready=" + (service_ready ? "1" : "0") + " → " +
             (decision.use_service ? "Service" : "Sidecar"));

  if (needs_tun && !is_admin_user) {
    // BUG-328: TUN + 非管理员统一优先拉起服务；若失败则按 SCM 三态注册表判定：
    //   - InstalledAndEnabled（单次启动瞬态超时/忙）→ 仅内存临时回退系统代理（persist_to_disk=false），
    //     保护 verge.yaml 中 enable_tun_mode=true，下次启动自动恢复 TUN；
    //   - NotInstalled / DisabledOrBroken（未装、UAC 取消、Start=4 禁用或路径损坏）→ 永久回退落盘
    //     （persist_to_disk=true），避免每次启动重复失败弹窗；
    //   两分支随后均以 Sidecar 模式拉起内核，保证本会话不断网！
    auto r = do_start_service(config_file);
    if (r.is_ok()) return r;

    const auto reg = runner ? runner->inspect_registration()
                            : service_mode::ScmServiceRegistration::NotInstalled;
    const bool persist_to_disk =
        (reg != service_mode::ScmServiceRegistration::InstalledAndEnabled);
    CWLOG_WARN(std::string("TUN service startup failed (") + r.error().message +
               "), fallback_to_system_proxy(persist_to_disk=" +
               (persist_to_disk ? "true" : "false") + ")");
    if (!persist_to_disk) {
      const std::string msg =
          "系统服务响应超时，本次会话已临时回退至系统代理模式（下次启动将自动恢复 TUN）：" +
          r.error().message;
      notify("tun_fallback_temporary", msg);
      events::EventBus::notice_message("warning", msg);
    } else {
      const std::string msg =
          "clash_verge_service 未安装或已被禁用，已回退至系统代理模式：" +
          r.error().message;
      notify("service_unavailable", msg);
      events::EventBus::notice_message("warning", msg);
    }
    fallback_to_system_proxy(persist_to_disk);
    disable_tun_in_runtime_yaml(config_file);
    return do_start_sidecar(config_file, ipc_pipe);
  }

  if (decision.use_service) {
    auto r = do_start_service(config_file);
    if (r.is_ok()) return r;
    if (is_admin_user) {
      CWLOG_WARN("Service start failed under admin privileges (" + r.error().message +
                 "), falling back to elevated Sidecar");
      return do_start_sidecar(config_file, ipc_pipe);
    }
    return r;
  }
  return do_start_sidecar(config_file, ipc_pipe);
}

Result<void> CoreManager::start_service_locked(const std::wstring& config_file) {
  if (config_file.empty()) {
    return Result<void>::err({2301, "config file path is empty"});
  }
  // ← Mini: src-tauri/src/core/manager/lifecycle.rs:151-176 prepare_startup_mode()
  //          + :183-235 wait_for_service_ready()（含 installer UAC，BUG-328 30s 等待）
  // 先清用户态残留（服务侧 start_clash 内部也会 stop_clash）
  std::set<uint32_t> exclude = {::GetCurrentProcessId()};
  kill_all_mini_cores(exclude);

  int service_ready_wait_ms = consts::kServiceWaitMaxMs;
  {
    std::lock_guard<std::mutex> hlk(test_hooks_mu_);
    if (start_auto_test_hooks_.has_value()) {
      service_ready_wait_ms = start_auto_test_hooks_->service_ready_wait_ms;
    }
  }

  auto runner = system::get_service_runner();
  if (!runner) {
    return Result<void>::err({2316, "service runner not configured"});
  }

  if (!runner->is_available()) {
    const auto reg = runner->inspect_registration();
    if (reg != service_mode::ScmServiceRegistration::InstalledAndEnabled) {
      const bool was_installed = (reg != service_mode::ScmServiceRegistration::NotInstalled);
      CWLOG_WARN(was_installed
                     ? "clash_verge_service 已禁用或 ImagePath 失效 → 启动安装修复流程（唯一服务名）"
                     : "clash_verge_service 未安装 → 启动安装流程（唯一服务名）");
      notify("service_missing",
             was_installed
                 ? "clash_verge_service 已禁用或 ImagePath 已失效，正在安装修复共用服务（需要 UAC 确认）"
                 : "clash_verge_service 未安装，正在启动安装程序（需要 UAC 确认）");
      auto ir = runner->run_installer(true);
      if (ir.is_err()) {
        notify("service_install_error",
               "安装共用服务 clash_verge_service 失败（UAC 取消或安装器错误）：" +
                   ir.error().message);
        return ir;
      }
      if (!runner->is_installed()) {
        notify("service_install_error",
               "安装器已执行但 clash_verge_service 仍未注册，请重试");
        return Result<void>::err(
            {2316, "installer ran but clash_verge_service is still not registered"});
      }
    }

    if (!runner->is_available()) {
      auto sr = runner->start_service();
      if (sr.is_err()) {
        notify("service_start_error",
               "clash_verge_service 启动失败（可能需要 UAC）：" + sr.error().message);
        return sr;
      }
      if (!runner->wait_for_ready(service_ready_wait_ms)) {
        notify("service_start_error",
               "clash_verge_service 已启动但 IPC 未就绪（" +
                   std::to_string(service_ready_wait_ms / 1000) +
                   "s 超时）；请确认服务以 SYSTEM 运行后重试");
        return Result<void>::err(
            {2317, "clash_verge_service not ready after start (IPC probe timeout)"});
      }
    }
  }

  mihomo::ServiceIpc ipc;
  auto cr = ipc.connect();
  if (cr.is_err()) {
    return Result<void>::err({2318, "connect service pipe failed: " + cr.error().message});
  }
  service_mode::ServiceIpcAdapter adapter(&ipc);

  auto core = locate_core_path();
  if (core.empty()) {
    auto rec = try_recover_core();
    if (rec.is_ok()) core = locate_core_path();
  }
  if (core.empty()) {
    return Result<void>::err({2302, "win-mihomo core not found (cores/ and sidecar both missing)"});
  }
  auto home = util::dirs::app_home_dir();
  auto payload = service_mode::build_clash_config_payload(
      utf::utf16_to_utf8(core), utf::utf16_to_utf8(util::dirs::ipc_path()),
      utf::utf16_to_utf8(config_file), utf::utf16_to_utf8(home),
      service_mode::default_log_config());

  // mixed-port（verge 优先，clash 兜底）用于 stop 后端口释放轮询
  uint16_t port = 0;
  if (auto v = config::Config::instance().verge().latest_arc()) {
    port = v->verge_mixed_port.value_or(0);
  }
  if (port == 0) {
    auto& clash = config::Config::instance().clash();
    auto arc = clash.latest_arc();
    if (arc) {
      try {
        const auto& m = arc->mapping();
        if (m.IsMap() && m["mixed-port"]) {
          port = static_cast<uint16_t>(m["mixed-port"].as<int>());
        }
      } catch (...) {
        port = 0;
      }
    }
  }

  auto sr = service_mode::start_with_service(adapter, payload, port);
  if (sr.is_err()) return sr;
  mode_.store(RunningMode::Service);
  pid_ = 0;  // 内核归 SCM 服务持有，非本进程子进程
  CWLOG_INFO("Service started core successfully (elevated SYSTEM, TUN-capable)");
  return Result<void>::ok();
}

Result<void> CoreManager::stop_sidecar_locked() {
  // ← state.rs:126-154 + BUG-326 超时留痕
  if (child_) {
    HANDLE h = child_;
    const uint32_t stopped_pid = pid_;
    child_ = nullptr;
    ::TerminateProcess(h, 0);
    const DWORD wait_rc = ::WaitForSingleObject(h, consts::kSidecarStopWaitMs);
    if (wait_rc == WAIT_TIMEOUT) {
      CWLOG_WARN("stop_sidecar_locked: WaitForSingleObject timed out (" +
                 std::to_string(consts::kSidecarStopWaitMs) + "ms) for pid=" +
                 std::to_string(stopped_pid) + ", falling back to kill_all_mini_cores");
    }
    ::CloseHandle(h);
    pid_ = 0;
  }
  // 日志线程随 EOF 或显式停止信号安全退出并回收
  join_log_threads_locked();
  mode_.store(RunningMode::NotRunning);
  // ← state.rs:153 kill_all 兜底（排除自身）
  std::set<uint32_t> exclude = {::GetCurrentProcessId()};
  kill_all_mini_cores(exclude);
  return Result<void>::ok();
}

Result<void> CoreManager::stop() {
  // BUG-407: 停核立即推进恢复纪元，使在途后台选点恢复任务自动失效退出
  selection_ensure_epoch_.fetch_add(1, std::memory_order_acq_rel);
  if (mode_.load() != RunningMode::NotRunning) {
    // BUG-406: 停核前于锁外执行第 0ms WS 断开与空闲 HTTP 连接池清理，消除关停与重装管道占用阻塞
    std::function<void()> pre_stop;
    std::function<mihomo::MihomoClient*()> api_provider;
    {
      std::lock_guard<std::mutex> hlk(test_hooks_mu_);
      pre_stop = pre_stop_hook_;
      api_provider = api_client_provider_;
    }
    if (pre_stop) pre_stop();
    if (api_provider) {
      if (auto* client = api_provider()) {
        client->http().clear_idle();
      }
    }
  }
  LifecycleLockGuard lock(*this);
  RunningMode m = mode_.load();
  if (m == RunningMode::Sidecar) {
    return stop_sidecar_locked();
  }
  if (m == RunningMode::Service) {
    // ← service.rs::stop_core_by_service：DELETE /clash/stop；失败再 kill_all 兜底
    mihomo::ServiceIpc ipc;
    if (ipc.connect().is_ok()) {
      service_mode::ServiceIpcAdapter adapter(&ipc);
      auto sr = service_mode::stop_with_service(adapter);
      if (sr.is_err()) {
        CWLOG_WARN("stop via service failed (fallback kill_all): " + sr.error().message);
      }
    } else {
      CWLOG_WARN("stop service core: connect service pipe failed (fallback kill_all)");
    }
    std::set<uint32_t> exclude = {::GetCurrentProcessId()};
    kill_all_mini_cores(exclude);
    mode_.store(RunningMode::NotRunning);
    return Result<void>::ok();
  }
  return Result<void>::ok();
}

std::optional<std::string> CoreManager::read_persisted_proxy_selection(
    const std::string& group) const {
  auto profiles = config::Config::instance().profiles().latest_arc();
  if (!profiles || !profiles->current) return std::nullopt;
  const auto* item = profiles->get_item(*profiles->current);
  if (!item || !item->selected) return std::nullopt;
  for (const auto& s : *item->selected) {
    if (s.name.value_or("") == group && s.now.has_value() && !s.now->empty()) {
      if (!util::is_dummy_node(*s.now) && !util::is_confirmed_fake_node(*s.now)) {
        return *s.now;
      }
    }
  }
  return std::nullopt;
}

void CoreManager::set_pre_stop_hook(std::function<void()> fn) {
  std::lock_guard<std::mutex> lk(test_hooks_mu_);
  pre_stop_hook_ = std::move(fn);
}

void CoreManager::set_api_client_provider(std::function<mihomo::MihomoClient*()> fn) {
  std::lock_guard<std::mutex> lk(test_hooks_mu_);
  api_client_provider_ = std::move(fn);
}

uint64_t CoreManager::bump_selection_ensure_epoch() {
  return selection_ensure_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

uint64_t CoreManager::selection_ensure_epoch() const {
  return selection_ensure_epoch_.load(std::memory_order_acquire);
}

void CoreManager::set_is_exiting_check(std::function<bool()> fn) {
  std::lock_guard<std::mutex> lk(test_hooks_mu_);
  is_exiting_fn_ = std::move(fn);
}

bool CoreManager::is_exiting() const {
  std::function<bool()> fn;
  {
    std::lock_guard<std::mutex> lk(test_hooks_mu_);
    fn = is_exiting_fn_;
  }
  return fn ? fn() : false;
}

bool CoreManager::has_start_auto_test_hooks() const {
  std::lock_guard<std::mutex> lk(test_hooks_mu_);
  return start_auto_test_hooks_.has_value();
}

Result<void> CoreManager::restart_with_restore(ICoreApiClient& api, const CoreOps& ops,
                                               const RestoreTimings& t) {
  // ← lifecycle.rs:106-148 + BUG-405 + BUG-407 + BUG-411：
  //   记录过滤合规目标（快照优先并回写，越界/缺失回退持久化）→ 停 → 启 →
  //   生产异步后台选点恢复（不阻塞 lifecycle 锁且取消前序恢复）/ 单测栈 Mock 保持同步 →
  //   不再在重启瞬间抢发 kick() 触发首轮延迟探针并发冲击。
  ScopedConfigUpdate update_guard(*this);
  auto saved = resolve_desired_proxy_selection(api);
  auto st = ops.stop();
  if (st.is_err()) return st;
  st = ops.start();
  if (st.is_err()) return st;
  if (api.is_production_singleton_api()) {
    spawn_ensure_proxy_group_selection(saved);
    events::EventBus::refresh_clash();
  } else {
    (void)ensure_proxy_group_selection(api, saved, t);
  }
  return Result<void>::ok();
}

std::optional<std::string> CoreManager::snapshot_proxy_group_now(ICoreApiClient& api) {
  // ← lifecycle.rs:296-315 + BUG-335 + BUG-405：读取失败 / now 空 / 内置出站 / 伪节点 / 已拉黑假节点 → 交由持久化保底或子集恢复
  auto group = api.get_group_by_name("PROXY");
  if (group.is_err()) {
    CWLOG_WARN("snapshot PROXY group failed (will fallback to persisted): " + group.error().message);
    return std::nullopt;
  }
  const auto& now = group.value().now;
  if (now.has_value() && !now->empty() && !is_builtin_outbound(*now) &&
      !util::is_dummy_node(*now) && !util::is_confirmed_fake_node(*now)) {
    CWLOG_INFO("snapshot PROXY group now: " + *now);
    return *now;
  }
  return std::nullopt;
}

std::optional<std::string> CoreManager::resolve_desired_proxy_selection(
    ICoreApiClient& api,
    std::optional<std::pair<std::optional<std::string>, std::string>>
        override_state) {
  const auto [persisted, raw_filter] =
      override_state.has_value() ? *override_state
                                 : enhance::read_persisted_proxy_and_filter();
  const std::string effective_filter = util::effective_filter_text(raw_filter);
  auto is_compliant = [&](const std::string& node) {
    return !node.empty() && !is_builtin_outbound(node) &&
           !util::is_dummy_node(node) && !util::is_confirmed_fake_node(node) &&
           util::match_node_filter(node, effective_filter);
  };

  if (auto snap = snapshot_proxy_group_now(api); snap.has_value()) {
    if (is_compliant(*snap)) {
      if (!override_state.has_value() && persisted != snap) {
        // BUG-407 (lifecycle.rs:335-339): 将合规实时快照同步落盘到当前 profile selected
        try {
          auto& profiles = config::Config::instance().profiles();
          auto latest = profiles.latest_arc();
          if (latest && latest->current && !latest->current->empty()) {
            const std::string uid = *latest->current;
            bool updated = false;
            profiles.edit_draft([&](config::IProfiles& d) {
              if (config::PrfItem* it = d.get_item_mut(uid)) {
                it->selected = std::vector<config::PrfSelected>{
                    config::PrfSelected{"PROXY", *snap}};
                updated = true;
              }
            });
            if (updated) {
              profiles.apply();
              (void)profiles.data_arc()->save_file();
            }
          }
        } catch (...) {
        }
      }
      return snap;
    }
    CWLOG_WARN("快照节点 " + *snap + " 不符合当前过滤范围「" +
               effective_filter + "」，尝试回退持久化合规选点");
  }
  if (persisted.has_value() && is_compliant(*persisted)) {
    return persisted;
  }
  return std::nullopt;
}

bool CoreManager::ensure_proxy_group_selection(
    ICoreApiClient& api, std::optional<std::string> preferred,
    const RestoreTimings& t,
    std::optional<std::pair<std::optional<std::string>, std::string>>
        override_state,
    uint64_t expected_epoch,
    bool* out_selection_changed,
    std::optional<uint64_t> start_manual_epoch) {
  if (out_selection_changed) *out_selection_changed = false;
  auto manual_preempted = [&]() -> bool {
    return start_manual_epoch.has_value() &&
           CoreMonitor::instance().manual_switch_epoch() != *start_manual_epoch;
  };
  auto should_abort = [&]() -> bool {
    if (is_exiting()) return true;
    if (expected_epoch != 0 &&
        selection_ensure_epoch_.load(std::memory_order_acquire) != expected_epoch) {
      return true;
    }
    // BUG-414：用户手动切点抢占在途的启动选点恢复
    if (manual_preempted()) {
      CWLOG_INFO("PROXY ensure preempted by manual node switch, abort");
      return true;
    }
    return false;
  };
  if (should_abort()) return false;

  // 1) 等 API 就绪（同步恢复默认 30s / 异步后台 12s，前 2s 使用 <=50ms 快速轮询压缩窗口期）
  const auto api_start = std::chrono::steady_clock::now();
  const auto api_deadline =
      api_start + std::chrono::milliseconds(t.api_ready_budget_ms);
  bool api_ready = false;
  while (std::chrono::steady_clock::now() < api_deadline) {
    if (should_abort()) return false;
    if (api.get_base_config().is_ok()) {
      api_ready = true;
      break;
    }
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - api_start)
            .count();
    const int step_ms =
        (elapsed_ms < 2000) ? (std::min)(t.api_ready_poll_ms, 50) : t.api_ready_poll_ms;
    std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
  }
  if (!api_ready) {
    CWLOG_WARN("core API not ready in budget, skip PROXY ensure");
    return false;
  }

  // 2) 等 PROXY 组成员填充（同步默认 20s / 异步后台 10s，前 2s 使用 <=50ms 快速轮询）
  const auto grp_start = std::chrono::steady_clock::now();
  const auto grp_deadline =
      grp_start + std::chrono::milliseconds(t.group_fill_budget_ms);
  std::vector<std::string> all;
  std::optional<std::string> current_now;
  bool grp_loaded = false;
  while (std::chrono::steady_clock::now() < grp_deadline) {
    if (should_abort()) return false;
    auto g = api.get_group_by_name("PROXY");
    if (g.is_ok() && g.value().all.has_value() && !g.value().all->empty()) {
      all = std::move(*g.value().all);
      current_now = g.value().now;
      grp_loaded = true;
      break;
    }
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - grp_start)
            .count();
    const int step_ms = (elapsed_ms < 2000)
                            ? (std::min)(t.group_fill_poll_ms, 50)
                            : (std::min)(t.group_fill_poll_ms, 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
  }
  if (!grp_loaded) {
    CWLOG_WARN("PROXY group fill timed out, skip PROXY ensure");
    return false;
  }

  const auto [persisted, raw_filter] =
      override_state.has_value() ? *override_state
                                 : enhance::read_persisted_proxy_and_filter();
  const std::string effective_filter = util::effective_filter_text(raw_filter);

  auto is_compliant_member = [&](const std::string& n) {
    return !n.empty() && !is_builtin_outbound(n) &&
           !util::is_dummy_node(n) && !util::is_confirmed_fake_node(n) &&
           util::match_node_filter(n, effective_filter) &&
           std::find(all.begin(), all.end(), n) != all.end();
  };

  std::optional<std::string> desired_target;
  if (preferred.has_value()) {
    if (is_compliant_member(*preferred)) {
      desired_target = *preferred;
    } else {
      CWLOG_INFO("skip PROXY restore: " + *preferred +
                 " is builtin/fake/missing/excluded by filter \"" +
                 effective_filter + "\", fallback to subset");
    }
  } else if (current_now.has_value() && is_compliant_member(*current_now)) {
    desired_target = *current_now;
  } else if (persisted.has_value() && is_compliant_member(*persisted)) {
    desired_target = *persisted;
  }

  auto select_and_persist_fallback = [&]() -> bool {
    if (should_abort()) return false;
    const std::string fb = pick_fallback_node(all, effective_filter);
    if (fb.empty()) {
      if (!effective_filter.empty()) {
        CWLOG_WARN("PROXY subset fallback empty under filter \"" + effective_filter + "\"");
      }
      return false;
    }
    auto sel = api.select_node_for_group("PROXY", fb);
    if (sel.is_err()) {
      CWLOG_WARN("PROXY fallback select failed: " + sel.error().message);
      return false;
    }
    if (manual_preempted()) return false;  // BUG-414：选点完成瞬间被手动切点抢占，不持久化
    CWLOG_INFO("PROXY fallback node selected: " + fb);
    if (out_selection_changed && (!current_now.has_value() || *current_now != fb)) {
      *out_selection_changed = true;
    }
    if (!override_state.has_value() &&
        util::match_node_filter(fb, effective_filter)) {
      try {
        auto& profiles = config::Config::instance().profiles();
        auto latest = profiles.latest_arc();
        if (latest && latest->current && !latest->current->empty()) {
          const std::string uid = *latest->current;
          bool updated = false;
          profiles.edit_draft([&](config::IProfiles& d) {
            if (config::PrfItem* it = d.get_item_mut(uid)) {
              it->selected = std::vector<config::PrfSelected>{
                  config::PrfSelected{"PROXY", fb}};
              updated = true;
            }
          });
          if (updated) {
            profiles.apply();
            (void)profiles.data_arc()->save_file();
          }
        }
      } catch (...) {
      }
    }
    return true;
  };

  bool ok = false;
  if (desired_target.has_value()) {
    if (!preferred.has_value() && current_now.has_value() &&
        *current_now == *desired_target) {
      CWLOG_INFO("PROXY group already aligned on compliant node: " + *desired_target);
      ok = true;
    } else {
      const auto sel_deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(t.select_budget_ms);
      for (;;) {
        if (should_abort()) return false;
        auto sel = api.select_node_for_group("PROXY", *desired_target);
        if (sel.is_ok()) {
          CWLOG_INFO("PROXY node ensured: " + *desired_target);
          if (out_selection_changed &&
              (!current_now.has_value() || *current_now != *desired_target)) {
            *out_selection_changed = true;
          }
          ok = true;
          break;
        }
        if (should_abort() || std::chrono::steady_clock::now() >= sel_deadline) {
          CWLOG_WARN("PROXY restore budget exhausted (" + *desired_target +
                     "), fallback to subset");
          ok = select_and_persist_fallback();
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(t.select_retry_ms));
      }
    }
  } else {
    ok = select_and_persist_fallback();
  }

  if (should_abort()) return ok;
  // 收尾清理：清除启动/重载窗口内落入已排除节点上的代理连接（BUG-405）
  (void)api.close_excluded_connections(raw_filter);
  return ok;
}

void CoreManager::abort_pending_selection_ensure() {
  selection_ensure_epoch_.fetch_add(1, std::memory_order_acq_rel);
}

void CoreManager::spawn_ensure_proxy_group_selection(
    std::optional<std::string> preferred) {
  const uint64_t epoch =
      selection_ensure_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (is_exiting() || has_start_auto_test_hooks()) return;
  const uint64_t start_manual_epoch = CoreMonitor::instance().manual_switch_epoch();

  std::function<mihomo::MihomoClient*()> api_provider;
  {
    std::lock_guard<std::mutex> lk(test_hooks_mu_);
    api_provider = api_client_provider_;
  }
  auto alive = alive_flag_;
  std::thread([this, alive, epoch, start_manual_epoch, preferred = std::move(preferred),
               api_provider = std::move(api_provider)]() mutable {
    std::this_thread::sleep_for(
        std::chrono::milliseconds(consts::kAsyncEnsureInitialSettleMs));
    if (!alive || !alive->load(std::memory_order_acquire) || is_exiting() ||
        selection_ensure_epoch_.load(std::memory_order_acquire) != epoch ||
        CoreMonitor::instance().manual_switch_epoch() != start_manual_epoch) {
      return;
    }

    RestoreTimings async_timings;
    async_timings.api_ready_budget_ms = consts::kAsyncApiReadyBudgetMs;
    async_timings.api_ready_poll_ms = consts::kAsyncApiReadyPollMs;
    async_timings.group_fill_budget_ms = consts::kAsyncGroupFillBudgetMs;
    async_timings.group_fill_poll_ms = consts::kAsyncGroupFillPollMs;
    async_timings.select_budget_ms = consts::kAsyncSelectBudgetMs;
    async_timings.select_retry_ms = consts::kAsyncSelectRetryMs;

    std::unique_ptr<mihomo::MihomoClient> local_client;
    mihomo::MihomoClient* client_ptr = api_provider ? api_provider() : nullptr;
    if (!client_ptr) {
      std::string secret;
      try {
        auto info = config::Config::instance().clash().latest_arc()->mapping();
        if (info["secret"] && info["secret"].IsScalar()) {
          secret = info["secret"].Scalar();
        }
      } catch (...) {
      }
      local_client = std::make_unique<mihomo::MihomoClient>(
          util::dirs::ipc_path(), secret);
      client_ptr = local_client.get();
    }

    CoreApiClientAdapter api(client_ptr);
    bool selection_changed = false;
    (void)ensure_proxy_group_selection(api, std::move(preferred), async_timings,
                                       std::nullopt, epoch, &selection_changed,
                                       start_manual_epoch);
    if (selection_changed && alive->load(std::memory_order_acquire) &&
        !is_exiting() &&
        selection_ensure_epoch_.load(std::memory_order_acquire) == epoch) {
      events::EventBus::refresh_proxies();
    }
  }).detach();
}

void CoreManager::restore_proxy_group_now(ICoreApiClient& api, const std::string& node,
                                          const RestoreTimings& t) {
  (void)ensure_proxy_group_selection(api, node, t);
}

Result<void> CoreManager::apply_config(ICoreApiClient& api, const std::string& config_path,
                                       const CoreOps& ops, const RestoreTimings& t) {
  // ← manager/config.rs:121-167 + BUG-405 + BUG-407 + BUG-411：
  //   reload_config 后生产改为异步 spawn_ensure_proxy_group_selection 并广播 refresh_clash
  ScopedConfigUpdate update_guard(*this);
  auto saved = resolve_desired_proxy_selection(api);
  auto reload = api.reload_config(true, config_path);
  if (reload.is_ok()) {
    CWLOG_INFO("Configuration applied");
    if (api.is_production_singleton_api()) {
      spawn_ensure_proxy_group_selection(saved);
      events::EventBus::refresh_clash();
    } else {
      (void)ensure_proxy_group_selection(api, saved, t);
    }
    return Result<void>::ok();
  }
  CWLOG_WARN("Failed to apply config via mihomo api (" + reload.error().message +
             "), restart core to apply it");
  auto rs = restart_with_restore(api, ops, t);
  if (rs.is_err()) {
    return Result<void>::err({2305, "Failed to apply config: " + rs.error().message});
  }
  CWLOG_INFO("Configuration applied after restart");
  return Result<void>::ok();
}

}  // namespace clashwin::core
