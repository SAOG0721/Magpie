"""Extract the production priority guard; replace only OS calls and its clock."""
from pathlib import Path
import sys

repo = Path(__file__).resolve().parents[1]
out = Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)
s = (repo / 'src/Magpie.Core/Renderer.cpp').read_text(encoding='utf-8-sig')
def extract_method(src: str, signature: str) -> str:
    start = src.index(signature)
    brace = src.index('{', start)
    end, depth = brace + 1, 1
    while depth:
        depth += (src[end] == '{') - (src[end] == '}')
        end += 1
    return src[start:end].replace('std::chrono::steady_clock::now()', 'testNow')

method = extract_method(s, 'void Renderer::_EnsureGpuPriority(')

prefix = r'''
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <deque>
#include <iostream>
#include <optional>
#include <string>
#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0)
#endif
static std::chrono::steady_clock::time_point testNow{};
static D3DKMT_SCHEDULINGPRIORITYCLASS priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
static D3DKMT_SCHEDULINGPRIORITYCLASS lastWrittenPriority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
static int reads=0, writes=0, infos=0, warns=0, errors=0;
static bool writeApplies=true;
static NTSTATUS writeStatus=0;
static std::deque<NTSTATUS> writeStatuses;
static std::deque<NTSTATUS> readStatuses;
NTSTATUS TestRead(HANDLE, D3DKMT_SCHEDULINGPRIORITYCLASS* out) {
  ++reads;
  NTSTATUS status=0;
  if (!readStatuses.empty()) { status=readStatuses.front(); readStatuses.pop_front(); }
  if (!status) *out=priority;
  return status;
}
NTSTATUS TestWrite(HANDLE, D3DKMT_SCHEDULINGPRIORITYCLASS value) {
  ++writes;
  lastWrittenPriority = value;
  NTSTATUS status = writeStatus;
  if (!writeStatuses.empty()) { status = writeStatuses.front(); writeStatuses.pop_front(); }
  if (!status && writeApplies) priority=value;
  return status;
}
#define D3DKMTGetProcessSchedulingPriorityClass TestRead
#define D3DKMTSetProcessSchedulingPriorityClass TestWrite
namespace fmt { template<class... T> std::string format(T...) { return {}; } }
struct Logger {
  static Logger& Get() { static Logger l; return l; }
  template<class T> void Info(T) { ++infos; }
  template<class T> void Warn(T) { ++warns; }
  template<class T> void Error(T) { ++errors; }
  void NTError(const char*, NTSTATUS) { ++errors; }
};
enum class GpuPriorityMode : uint32_t { Normal = 0, High = 1, Realtime = 2 };
struct Renderer {
  std::chrono::steady_clock::time_point _nextGpuPriorityCheck{};
  GpuPriorityMode _desiredGpuPriority = GpuPriorityMode::Realtime;
  std::optional<int> _savedGpuPriorityClass;
  bool _gpuPriorityRealtimeDenied = false;
  bool _gpuPriorityVerified=false, _gpuPriorityFailureLogged=false;
  void _EnsureGpuPriority(bool force=false) noexcept;
};
'''
tests = r'''
int main() {
  using namespace std::chrono_literals;
  // Default-constructed Renderer targets REALTIME.
  {
    Renderer defaultMode;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
    defaultMode._EnsureGpuPriority(true);
    assert(defaultMode._gpuPriorityVerified && priority == D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME);
  }
  reads = writes = infos = warns = errors = 0;
  priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
  Renderer r;
  r._desiredGpuPriority = GpuPriorityMode::High;
  r._EnsureGpuPriority(true);
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH && reads==2 && writes==1 && r._gpuPriorityVerified);
  // Normal frame loops do no kernel work until the next 100 ms check.
  for(int i=0;i<1000;++i) r._EnsureGpuPriority();
  assert(reads==2 && writes==1);
  // Drift to NORMAL repairs back to HIGH at the 100 ms cadence.
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
  testNow+=99ms; r._EnsureGpuPriority();
  assert(reads==2 && writes==1 && priority==D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL);
  testNow+=1ms; r._EnsureGpuPriority();
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH && writes==2 && r._gpuPriorityVerified);
  // Drift to REALTIME also repairs back to HIGH at the 100 ms cadence.
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME;
  testNow+=99ms; r._EnsureGpuPriority();
  assert(writes==2 && priority==D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME);
  testNow+=1ms; r._EnsureGpuPriority();
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH && writes==3 && r._gpuPriorityVerified);
  // Resource recreation checks immediately, even within the same interval.
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL; r._EnsureGpuPriority(true);
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH && writes==4 && r._gpuPriorityVerified);
  // A denied request is not reported as verified and does not spam errors.
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL; writeStatus=-1;
  r._EnsureGpuPriority(true); assert(!r._gpuPriorityVerified && errors==1);
  testNow+=1s; r._EnsureGpuPriority(); assert(errors==1);
  writeStatus=0; testNow+=1s; r._EnsureGpuPriority();
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH && r._gpuPriorityVerified && !r._gpuPriorityFailureLogged);
  // An OS success without the requested readback is also a failure.
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL; writeApplies=false;
  r._EnsureGpuPriority(true); assert(!r._gpuPriorityVerified && errors==2);
  writeApplies=true; r._EnsureGpuPriority(true);
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH && r._gpuPriorityVerified);
  // Failed initial query can be repaired; failed verification remains unknown.
  readStatuses={-1,0}; r._EnsureGpuPriority(true); assert(r._gpuPriorityVerified);
  readStatuses={-1,-1}; r._EnsureGpuPriority(true); assert(!r._gpuPriorityVerified && errors==3);
  r._EnsureGpuPriority(true); assert(r._gpuPriorityVerified);
  const int written=writes; r._EnsureGpuPriority(true); assert(writes==written);

  // Already at HIGH verifies without issuing any write.
  {
    Renderer alreadyHigh;
    alreadyHigh._desiredGpuPriority = GpuPriorityMode::High;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH;
    const int readsBefore = reads;
    const int writesBefore = writes;
    alreadyHigh._EnsureGpuPriority(true);
    assert(alreadyHigh._gpuPriorityVerified);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
    assert(reads == readsBefore + 1 && writes == writesBefore);
  }

  // Starting at REALTIME repairs down to HIGH immediately on forced check.
  {
    Renderer fromRealtime;
    fromRealtime._desiredGpuPriority = GpuPriorityMode::High;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME;
    const int writesBefore = writes;
    fromRealtime._EnsureGpuPriority(true);
    assert(fromRealtime._gpuPriorityVerified);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
    assert(writes == writesBefore + 1);
  }

  // Normal mode verifies NORMAL and repairs drift from HIGH back to NORMAL.
  {
    Renderer normalMode;
    normalMode._desiredGpuPriority = GpuPriorityMode::Normal;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH;
    normalMode._EnsureGpuPriority(true);
    assert(normalMode._gpuPriorityVerified);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL);
    assert(lastWrittenPriority == D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL);
  }

  // Realtime mode elevates to REALTIME when permitted.
  {
    Renderer realtimeOk;
    realtimeOk._desiredGpuPriority = GpuPriorityMode::Realtime;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
    realtimeOk._EnsureGpuPriority(true);
    assert(realtimeOk._gpuPriorityVerified);
    assert(!realtimeOk._gpuPriorityRealtimeDenied);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME);
  }

  // Realtime mode receiving STATUS_PRIVILEGE_NOT_HELD latches fallback to HIGH.
  {
    Renderer realtimeDenied;
    realtimeDenied._desiredGpuPriority = GpuPriorityMode::Realtime;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
    writeStatuses = { static_cast<NTSTATUS>(0xC0000061), STATUS_SUCCESS };
    const int warnsBefore = warns;
    realtimeDenied._EnsureGpuPriority(true);
    assert(realtimeDenied._gpuPriorityRealtimeDenied);
    assert(realtimeDenied._gpuPriorityVerified);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
    assert(warns == warnsBefore + 1);
    // Subsequent checks stay on HIGH without requesting REALTIME again.
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
    realtimeDenied._EnsureGpuPriority(true);
    assert(lastWrittenPriority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
  }

  // Realtime mode receiving STATUS_ACCESS_DENIED also latches fallback to HIGH.
  {
    Renderer realtimeAccessDenied;
    realtimeAccessDenied._desiredGpuPriority = GpuPriorityMode::Realtime;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
    writeStatuses = { static_cast<NTSTATUS>(0xC0000022), STATUS_SUCCESS };
    realtimeAccessDenied._EnsureGpuPriority(true);
    assert(realtimeAccessDenied._gpuPriorityRealtimeDenied);
    assert(realtimeAccessDenied._gpuPriorityVerified);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
  }

  std::cout << "PASS: Normal/High/Realtime GPU priority, 100ms cadence, drift repair, and privilege fallback\n";
}
'''
(out/'gpu_priority.cpp').write_text(prefix+method+tests, encoding='utf-8')
print('Extracted production GPU priority guard')
