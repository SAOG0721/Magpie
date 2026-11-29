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
#include <string>
#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0)
#endif
static std::chrono::steady_clock::time_point testNow{};
static D3DKMT_SCHEDULINGPRIORITYCLASS priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
static int reads=0, writes=0, infos=0, errors=0;
static bool writeApplies=true;
static NTSTATUS writeStatus=0;
static NTSTATUS realtimeWriteStatus=0;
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
  assert(value == D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME || value == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
  if (value == D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME && realtimeWriteStatus != 0) {
    return realtimeWriteStatus;
  }
  if (!writeStatus && writeApplies) priority=value;
  return writeStatus;
}
#define D3DKMTGetProcessSchedulingPriorityClass TestRead
#define D3DKMTSetProcessSchedulingPriorityClass TestWrite
namespace fmt { template<class... T> std::string format(T...) { return {}; } }
struct Logger {
  static Logger& Get() { static Logger l; return l; }
  template<class T> void Info(T) { ++infos; }
  template<class T> void Error(T) { ++errors; }
  void NTError(const char*, NTSTATUS) { ++errors; }
};
struct Renderer {
  std::chrono::steady_clock::time_point _nextGpuPriorityCheck{};
  bool _gpuPriorityVerified=false, _gpuPriorityFailureLogged=false;
  bool _gpuPriorityRealtimeDenied=false;
  void _EnsureGpuPriority(bool force=false) noexcept;
};
'''
tests = r'''
int main() {
  using namespace std::chrono_literals;
  Renderer r;
  r._EnsureGpuPriority(true);
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME && reads==2 && writes==1 && r._gpuPriorityVerified);
  // Normal frame loops do no kernel work until the next 25 ms check.
  for(int i=0;i<1000;++i) r._EnsureGpuPriority();
  assert(reads==2 && writes==1);
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH;
  testNow+=24ms; r._EnsureGpuPriority();
  assert(reads==2 && writes==1 && priority==D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
  testNow+=1ms; r._EnsureGpuPriority();
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME && writes==2 && r._gpuPriorityVerified);
  // Resource recreation checks immediately, even within the same interval.
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL; r._EnsureGpuPriority(true);
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME && writes==3 && r._gpuPriorityVerified);
  // A denied request is not reported as verified and does not spam errors.
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL; writeStatus=-1;
  r._EnsureGpuPriority(true); assert(!r._gpuPriorityVerified && errors==1);
  testNow+=1s; r._EnsureGpuPriority(); assert(errors==1);
  writeStatus=0; testNow+=1s; r._EnsureGpuPriority();
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME && r._gpuPriorityVerified && !r._gpuPriorityFailureLogged);
  // An OS success without the requested readback is also a failure.
  priority=D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL; writeApplies=false;
  r._EnsureGpuPriority(true); assert(!r._gpuPriorityVerified && errors==2);
  writeApplies=true; r._EnsureGpuPriority(true);
  assert(priority==D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME && r._gpuPriorityVerified);
  // Failed initial query can be repaired; failed verification remains unknown.
  readStatuses={-1,0}; r._EnsureGpuPriority(true); assert(r._gpuPriorityVerified);
  readStatuses={-1,-1}; r._EnsureGpuPriority(true); assert(!r._gpuPriorityVerified && errors==3);
  r._EnsureGpuPriority(true); assert(r._gpuPriorityVerified);
  const int written=writes; r._EnsureGpuPriority(true); assert(writes==written);

  // STATUS_PRIVILEGE_NOT_HELD on REALTIME falls back cleanly to HIGH and stops retrying REALTIME.
  {
    Renderer nonAdmin;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
    realtimeWriteStatus = static_cast<NTSTATUS>(0xC0000061L);
    const int writesBefore = writes;
    nonAdmin._EnsureGpuPriority(true);
    assert(nonAdmin._gpuPriorityRealtimeDenied);
    assert(nonAdmin._gpuPriorityVerified);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
    assert(writes == writesBefore + 2); // 1 denied REALTIME + 1 HIGH
    // Subsequent periodic check sees HIGH already set and issues no write.
    const int writesAfterFallback = writes;
    testNow += 1s; nonAdmin._EnsureGpuPriority();
    assert(writes == writesAfterFallback && nonAdmin._gpuPriorityVerified);
    // Drift from HIGH to NORMAL repairs back to HIGH directly without retrying REALTIME.
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
    testNow += 1s; nonAdmin._EnsureGpuPriority();
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH && writes == writesAfterFallback + 1 && nonAdmin._gpuPriorityVerified);
  }

  // STATUS_ACCESS_DENIED on REALTIME when already at HIGH verifies without redundant HIGH write.
  {
    Renderer alreadyHigh;
    priority = D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH;
    realtimeWriteStatus = static_cast<NTSTATUS>(0xC0000022L);
    const int writesBefore = writes;
    alreadyHigh._EnsureGpuPriority(true);
    assert(alreadyHigh._gpuPriorityRealtimeDenied);
    assert(alreadyHigh._gpuPriorityVerified);
    assert(priority == D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
    assert(writes == writesBefore + 1); // only the single denied REALTIME attempt
  }
  realtimeWriteStatus = 0;

  std::cout << "PASS: REALTIME priority, privilege-denied HIGH fallback, readback, drift repair, and recovery\n";
}
'''
(out/'gpu_priority.cpp').write_text(prefix+method+tests, encoding='utf-8')
print('Extracted production GPU priority guard')
