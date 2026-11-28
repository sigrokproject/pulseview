# InputFile reader lifetime — validation, 28 November 2026

Opening an empty raw input is rejected with “Failed to read file”, but the
original InputFile leaves its ifstream open. Eight rejected imports left eight
open file descriptors on Linux. Successful open followed by close or object
destruction before run also leaked the reader. Repeated failures can therefore
consume process resources and, on Windows, keep files in use.

The reader now has one unique_ptr owner. open retains it locally until device
registration succeeds, close releases a pending reader, and run takes ownership
locally so normal completion and exception unwinding both close it. Replay
reopens the file as before. Packet handling, parser calls, buffer size and Stop
placement are unchanged.

The independent resource check observes /proc/self/fd on Linux and an exclusive
CreateFileW open on Windows. A positive control verifies that it can detect a
reader while an import is active. It also compares every imported byte with a
9 MiB + 17 byte fixture, including replay after EOF, Stop with an exact prefix,
and a complete replay after Stop. One END is required for each run. No hardware
is opened or scanned by the check.

This isolated change is based on upstream af02198741b4e57c9f9b796bd5e6c0f2ae9f2f2b.
Linux (VMware): release build with decoding enabled and CTest 1/1 pass
(11 existing Boost cases). The new check fails three resource contracts on
the original source; all eight checks pass with the correction. The local
DLA fork separately passes its 85 regression tests before and after the fix.

Windows 11 build 22000 (KVM nested in the Linux VMware VM): release build with
decoding enabled and CTest 1/1 pass (11 existing Boost cases). The original
source fails the same three resource contracts; all eight checks pass with the
correction. The failed original also prevents removal of its temporary fixture
directory while its leaked handles remain open. Build and source manifests were
verified for all 385 source files on both systems. The validation document is
added separately after testing and does not change those tested sources.

Two earlier Windows checker builds were rejected: the first omitted the normal
QT_NO_KEYWORDS definition, and the second tried to discard unused settings
functions with PE linker garbage collection. The final checker links the real
PulseView objects and libraries from the complete build; no settings stubs or
product workarounds are used.

The correction concerns host-side file lifetime. No acquisition or electrical
behavior is changed or qualified, and no installed GUI binary was replaced.
Exception cleanup is covered by ownership review; the check does not force a
run-time parser exception or certify arbitrary concurrent callers.

On Linux, the standalone check can be built from a configured source tree:

```sh
c++ -std=c++17 -fPIC -DQT_NO_KEYWORDS -ffunction-sections -fdata-sections -I. \
  contrib/check-inputfile.cpp pv/devices/device.cpp pv/devices/file.cpp \
  pv/devices/inputfile.cpp -Wl,--gc-sections \
  $(pkg-config --cflags --libs libsigrokcxx Qt5Widgets) -lboost_filesystem \
  -o /tmp/check-inputfile
/tmp/check-inputfile
```

The Windows check uses the normal PulseView build objects and libraries,
excluding the Boost test main and test cases, plus the check's own main.
The original-source control replaces the InputFile object and header only.

