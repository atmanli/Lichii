#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Game-free allocation failure test for Nx2PresentReleases.

Compiles the production header with minimal timing and syncpoint doubles.
Runs in a separate process to avoid overriding allocation in the Catch2 suite.
Requires Python 3 and a Linux GCC/Clang C++20 compiler with UBSan.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STUBS = {
    'common/common_types.h': r"""#pragma once
#include <cstdint>
using u32=std::uint32_t; using s32=std::int32_t; using s64=std::int64_t;
""",
    'common/logging.h': r"""#pragma once
#define LOG_WARNING(...) ((void)0)
""",
    'core/core_timing.h': r"""#pragma once
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include "common/common_types.h"
namespace Core::Timing {
using ns=std::chrono::nanoseconds;
using EventType=std::function<std::optional<ns>(s64,ns)>;
inline auto CreateEvent(const char*,EventType f){return std::make_shared<EventType>(std::move(f));}
struct CoreTiming {
 ns now{}, due{}; std::shared_ptr<EventType> event;
 ns GetGlobalTimeNs() const{return now;}
 void ScheduleEvent(ns n,const std::shared_ptr<EventType>& e,bool){due=n;event=e;}
 void UnscheduleEvent(const std::shared_ptr<EventType>& e){if(event==e) event.reset();}
 void Advance(ns n){now+=n;while(event && now>=due){auto e=std::move(event);(*e)(0,now-due);}}
};}
""",
    'video_core/host1x/syncpoint_manager.h': r"""#pragma once
#include "common/common_types.h"
namespace Tegra::Host1x {struct SyncpointManager {u32 v{};u32 GetGuestSyncpointValue(u32) const{return v;}void IncrementGuest(u32){++v;}};}
""",
}
CPP = r"""#include <cstdlib>
#include <new>
#include <iostream>
#include <cassert>
#include <array>
thread_local int fail_count=0; thread_local bool injected=false;
void* operator new(std::size_t n){if(fail_count>0 && --fail_count==0){injected=true;throw std::bad_alloc();} if(void* p=std::malloc(n?n:1)) return p;throw std::bad_alloc();}
void operator delete(void* p) noexcept{std::free(p);} void operator delete(void* p,std::size_t) noexcept{std::free(p);}
#include "nx2_present_queue.h"
using namespace std::chrono_literals;
using Service::Nx2PresentReleases;
int main(){int faults=0,escaped=0,bad_recovery=0,leaks=0,bad_deadline=0,controls=0;
for(u32 initial: {0u,42u,0xfffffffeu}) for(int warm=0;warm<60;++warm) for(int nth=1;nth<=12;++nth){
 Core::Timing::CoreTiming timing; Tegra::Host1x::SyncpointManager sync;sync.v=initial;
 int outstanding=0;bool bad=false,wrong_deadline=false;
 {
 Nx2PresentReleases q(timing,sync,[&]()->std::optional<u32>{if(outstanding)return std::nullopt;++outstanding;return 1;},[&](u32){--outstanding;});
 u32 expected=initial;
 for(int i=0;i<warm;++i){auto r=q.Queue(0ns);assert(r && r->value==++expected);r->on_composited();}
 // Pending earlier release is needed to check the monotone returned deadline.
 if(warm){auto a=q.Queue(10ms);assert(a && a->value==++expected && a->deadline==timing.now+10ms);a->on_composited();}
 auto expected_before=expected;std::optional<Nx2PresentReleases::Release> r;
 injected=false;fail_count=nth;
 try{r=q.Queue(100ms);}catch(const std::bad_alloc&){++escaped;bad=true;}
 fail_count=0;bool hit=injected;
 if(hit){++faults;if(r)bad=true;} else {++controls;if(!r || r->value!=++expected || r->deadline!=timing.now+100ms)bad=true;else r->on_composited();}
 auto retry=q.Queue(20ms);
 if(!retry || retry->value!=expected+1)bad=true;
 if(retry){if(retry->deadline!=timing.now+(hit?20ms:100ms))wrong_deadline=true;retry->on_composited();}
 timing.Advance(200ms);
 if(sync.v!=expected+1)bad=true;
 if(hit && expected!=expected_before)bad=true;
 }
 if(outstanding)++leaks;
 if(bad)++bad_recovery;
 if(wrong_deadline)++bad_deadline;
}
std::cout<<"faults="<<faults<<" controls="<<controls<<" escaped="<<escaped<<" bad_recovery="<<bad_recovery<<" leaked="<<leaks<<" bad_deadline="<<bad_deadline<<'\n';
return faults == 0 || controls == 0 || escaped || bad_recovery || leaks || bad_deadline;
}
"""

with tempfile.TemporaryDirectory() as temp:
    work = Path(temp)
    for name, body in STUBS.items():
        target = work / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(body)
    source = work / "test.cpp"
    source.write_text(CPP)
    shutil.copyfile(ROOT / "src/core/hle/service/nx2_present_queue.h",
                    work / "nx2_present_queue.h")
    compilers = [path for name in ("g++", "clang++") if (path := shutil.which(name))]
    if not compilers:
        raise SystemExit("No GCC or Clang C++ driver available")
    for compiler in compilers:
        output = work / Path(compiler).name
        subprocess.run([compiler, "-std=c++20", "-O1", "-g", "-fsanitize=undefined",
                        "-pthread", "-I", str(work), str(source), "-o", str(output)], check=True)
        subprocess.run([str(output)], check=True)
