/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cstring>
#include <string>
#include <rex/kernel/xam/module.h>
#include <rex/kernel/xam/private.h>
#include <rex/kernel/xam/online.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/string.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xenumerator.h>
#include <rex/system/xtypes.h>

#if REX_PLATFORM_WIN32
#include <rex/platform.h>
#endif

#include <fmt/format.h>

namespace rex {
namespace kernel {
namespace xam {

REXCVAR_DECLARE(std::string, xnet_title_server_info);  // xam_net.cpp
using namespace rex::system;
using namespace rex::system::xam;

// https://github.com/LestaD/SourceEngine2007/blob/master/se2007/engine/xboxsystem.cpp#L518
uint32_t xeXamEnumerate(uint32_t handle, uint32_t flags, mapped_void buffer_ptr,
                        uint32_t buffer_size, uint32_t* items_returned, uint32_t overlapped_ptr) {
  assert_true(flags == 0);

  auto e = REX_KERNEL_OBJECTS()->LookupObject<XEnumerator>(handle);
  if (!e) {
    return X_ERROR_INVALID_HANDLE;
  }

  auto run = [e, buffer_ptr](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    X_RESULT result;
    uint32_t item_count = 0;
    if (!buffer_ptr) {
      result = X_ERROR_INVALID_PARAMETER;
    } else {
      result = e->WriteItems(buffer_ptr.guest_address(), buffer_ptr.as<uint8_t*>(), &item_count);
    }
    extended_error = X_HRESULT_FROM_WIN32(result);
    length = item_count;
    return result;
  };

  if (items_returned) {
    assert_true(!overlapped_ptr);
    uint32_t extended_error;
    uint32_t item_count;
    X_RESULT result = run(extended_error, item_count);
    *items_returned = result == X_ERROR_SUCCESS ? item_count : 0;
    return result;
  } else if (overlapped_ptr) {
    assert_true(!items_returned);
    REX_KERNEL_STATE()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
    return X_ERROR_IO_PENDING;
  } else {
    assert_always();
    return X_ERROR_INVALID_PARAMETER;
  }
}

u32 XamEnumerate_entry(u32 handle, u32 flags, mapped_void buffer, u32 buffer_length,
                       mapped_u32 items_returned, ppc_ptr_t<XAM_OVERLAPPED> overlapped) {
  uint32_t dummy;
  auto result =
      xeXamEnumerate(handle, flags, buffer, buffer_length,
                     !overlapped.guest_address() ? &dummy : nullptr, overlapped.guest_address());
  if (!overlapped && items_returned) {
    *items_returned = dummy;
  }
  return result;
}

// a title's own servers (XTitleServerCreateEnumerator: XLIVEBASE 0xFC, message 0x58039, a 212-byte request
// whose first 200 bytes are the server-info filter): one server, the in-game stand-in for the title's services
// (10.77.254.1; nothing leaves the PC). Items are XTITLE_SERVER_INFO: inaServer (4), dwFlags (4), szServerInfo (200).
class TitleServerEnumerator : public XEnumerator {
 public:
  TitleServerEnumerator(KernelState* kernel_state, size_t items) : XEnumerator(kernel_state, items, 208) {}
  void* extra = nullptr;
  bool done = false;
  uint32_t WriteItems(uint32_t, uint8_t* buffer_data, uint32_t* written_count) override {
    if (done) return X_ERROR_NO_MORE_FILES;
    done = true;
    std::memset(buffer_data, 0, 208);
    std::memcpy(buffer_data, kTitleServer, 4);
    const auto* filter = static_cast<const char*>(extra);
    size_t n = 0;
    while (filter && n < 199 && filter[n]) ++n;
    // the title picks its servers by this text: the filter asked for, else xnet_title_server_info (set by the
    // title-specific code, which knows what its title matches)
    const std::string info = REXCVAR_GET(xnet_title_server_info);
    if (n) {
      std::memcpy(buffer_data + 8, filter, n);
    } else {
      std::memcpy(buffer_data + 8, info.data(), std::min<size_t>(info.size(), 199));
    }
    REXKRNL_INFO("XAM title servers: one stand-in server 10.77.254.1 (filter \"{}\")", std::string(filter ? filter : "", n));
    *written_count = 1;
    return X_ERROR_SUCCESS;
  }
};

u32 XamCreateEnumeratorHandle_entry(u32 unk1, u32 unk2, u32 unk3, u32 unk4, u32 unk5, u32 unk6,
                                    u32 unk7, u32 unk8) {
  // (user index, app id, open message, close message, extra size, item count, flags, out handle)
  REXKRNL_INFO("XAM XamCreateEnumeratorHandle(user {}, app {:08X}, open {:08X}, close {:08X}, extra {}, items {}, "
               "flags {:08X}) (0xFC/0x58039: title servers, answered; 0xFC/0x58040: Marketplace offers, refused)",
               unk1, unk2, unk3, unk4, unk5, unk6, unk7);
  if (unk2 == 0xFC && unk3 == 0x58039 && unk8) {
    auto e = make_object<TitleServerEnumerator>(REX_KERNEL_STATE(), std::max<u32>(unk6, 1));
    void* extra = nullptr;
    if (XFAILED(e->Initialize(unk1, unk2, unk3, unk4, unk7, unk5, &extra))) return X_ERROR_INVALID_PARAMETER;
    e->extra = extra;
    memory::store_and_swap<uint32_t>(REX_KERNEL_STATE()->memory()->TranslateVirtual<uint8_t*>(unk8), e->handle());
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_INVALID_PARAMETER;
}

u32 XamGetPrivateEnumStructureFromHandle_entry(u32 handle, mapped_u32 out_object_ptr) {
  auto e = REX_KERNEL_OBJECTS()->LookupObject<XEnumerator>(handle);
  if (!e) {
    return X_STATUS_INVALID_HANDLE;
  }

  // Caller takes the reference.
  // It's released in ObDereferenceObject.
  e->RetainHandle();

  if (out_object_ptr.guest_address()) {
    *out_object_ptr = e->guest_object();
  }

  return X_STATUS_SUCCESS;
}

}  // namespace xam
}  // namespace kernel
}  // namespace rex

REX_EXPORT(__imp__XamEnumerate, rex::kernel::xam::XamEnumerate_entry)
REX_EXPORT(__imp__XamCreateEnumeratorHandle, rex::kernel::xam::XamCreateEnumeratorHandle_entry)
REX_EXPORT(__imp__XamGetPrivateEnumStructureFromHandle,
           rex::kernel::xam::XamGetPrivateEnumStructureFromHandle_entry)
