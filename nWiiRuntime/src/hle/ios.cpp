#include "runtime/log.h"
#include "runtime/platform/platform.h"
#include "runtime/config.h"
#include "runtime/cpu_context.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>
#include <thread>
#include "runtime/hw/hw.h"
#include <chrono>
#include "runtime/event_scheduler.h"
#include "runtime/os_thread.h"
#include "runtime/virtual_disc.h"

using namespace nwii::runtime;

namespace nwii::runtime {
    std::string read_guest_string(CPUContext &ctx, uint32_t addr, int max_len = 256);
    bool valid_callback(uint32_t cb);
}

#include "runtime/ios_device.h"
#include "runtime/ios_kernel.h"
#include "runtime/devices.h"
#include <iostream>
#include <vector>

extern "C" void run_game(nwii::runtime::CPUContext &ctx);

namespace {
    static const bool s_env_sample_val = (std::getenv("NWII_SAMPLE") != nullptr);
    static const bool s_env_debug_val = (std::getenv("NWII_DEBUG") != nullptr);
    // Read once: these gate logging inside the context save/restore helpers,
    // which run on every interrupt and reschedule. Uncached getenv on a hot
    // path takes the global environment lock (environ_lock contention).
    static const bool s_env_dbg_save_val =
        (std::getenv("NWII_DBG_SAVE") != nullptr);
    static const bool s_env_dbg_ctx_val =
        (std::getenv("NWII_DBG_CTX") != nullptr);
    static const bool s_env_dbg_loadctx_val =
        (std::getenv("NWII_DBG_LOADCTX") != nullptr);
}
static inline bool s_env_sample() { return s_env_sample_val; }
static inline bool s_env_debug() { return s_env_debug_val; }
static inline bool s_env_dbg_save() { return s_env_dbg_save_val; }
static inline bool s_env_dbg_ctx() { return s_env_dbg_ctx_val; }
static inline bool s_env_dbg_loadctx() { return s_env_dbg_loadctx_val; }

static uint32_t phys_to_virt(uint32_t addr) {
  if (addr == 0)
    return 0;
  if (addr >= 0x80000000 && addr < 0x94000000)
    return addr;
  if (addr >= 0x00800000 && addr < 0x04000000)
    return addr | 0x90000000;
  if (addr < 0x00800000)
    return addr | 0x80000000;
  if (addr >= 0x10000000 && addr < 0x14000000)
    return addr | 0x90000000;
  return addr;
}

std::string nwii::runtime::read_guest_string(CPUContext &ctx, uint32_t addr,
                                     int max_len) {
  std::string path;
  if (addr == 0) {
    if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
      std::cout << "[HLE IOS] read_guest_string: null address! pc=0x" << std::hex
                << ctx.pc << " lr=0x" << ctx.lr << std::dec << std::endl;
    }
    return path;
  }
  uint32_t vaddr = phys_to_virt(addr);
  if (vaddr >= 0x80000000 && vaddr < 0x94000000) {
    for (int i = 0; i < max_len; ++i) {
      char c = ctx.mmu.read8(vaddr + i);
      if (c == '\0')
        break;
      if (c >= 32 && c <= 126)
        path += c;
    }
    if (path.empty()) {
      if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
        std::cout << "[HLE IOS] read_guest_string: string at 0x" << std::hex
                  << addr << " (vaddr 0x" << vaddr
                  << ") is empty (first char is 0x" << (int)ctx.mmu.read8(vaddr)
                  << ") pc=0x" << ctx.pc << " lr=0x" << ctx.lr << std::dec
                  << std::endl;
      }
    }
  } else {
    if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
      std::cout << "[HLE IOS] read_guest_string: invalid translated address 0x"
                << std::hex << vaddr << " (orig: 0x" << addr << ") pc=0x"
                << ctx.pc << " lr=0x" << ctx.lr << std::dec << std::endl;
    }
  }
  return path;
}

static constexpr int32_t IPC_EIO = -8;


static constexpr uint32_t IPC_POOL_BASE = 0x93EE0000;
static constexpr uint32_t IPC_SLOT_SIZE = 128; 
static constexpr uint32_t IPC_POOL_SLOTS = 64;
static uint32_t ipc_pool_next = 0; 




static uint32_t ios_guest_heap_ptr = 0x93E40000;
static uint32_t ios_ipc_heap_ptr = 0x93E00000;

static uint32_t ios_guest_alloc(CPUContext &ctx, uint32_t size, uint32_t align,
                                int heap_id = 0) {
  if (align < 32)
    align = 32;
  
  uint32_t &heap =
      (heap_id == 0 && size <= 128) ? ios_ipc_heap_ptr : ios_guest_heap_ptr;
  heap = (heap + align - 1) & ~(align - 1);
  uint32_t ptr = heap;
  heap += (size + align - 1) & ~(align - 1);
  for (uint32_t i = 0; i < size; ++i)
    ctx.mmu.write8(ptr + i, 0);
  return ptr;
}

static uint32_t ipc_pool_alloc(CPUContext &ctx) {
  uint32_t slot = ipc_pool_next;
  ipc_pool_next = (ipc_pool_next + 1) % IPC_POOL_SLOTS;
  uint32_t ptr = IPC_POOL_BASE + slot * IPC_SLOT_SIZE;
  
  for (uint32_t i = 0; i < IPC_SLOT_SIZE; ++i)
    ctx.mmu.write8(ptr + i, 0);
  return ptr;
}


bool nwii::runtime::valid_callback(uint32_t cb) {
  return cb != 0 && cb != 0xFFFFFFFFu && cb >= 0x80000000u && cb < 0x82000000u;
}

static std::shared_ptr<std::ifstream> g_disc_file;
static bool g_disc_is_wbfs = false;
static uint32_t g_wbfs_block_size = 0;
static std::vector<uint16_t> g_wbfs_bat;

static bool init_wbfs(const std::filesystem::path &path) {
  auto file = std::make_shared<std::ifstream>(path, std::ios::binary);
  if (!file->is_open())
    return false;

  char magic[4];
  file->read(magic, 4);
  if (magic[0] != 'W' || magic[1] != 'B' || magic[2] != 'F' ||
      magic[3] != 'S') {
    return false;
  }

  uint8_t shift;
  file->read(reinterpret_cast<char *>(&shift), 1);
  g_wbfs_block_size = 1u << (shift + 17);

  file->seekg(0, std::ios::end);
  size_t file_size = file->tellg();
  file->seekg(0x100, std::ios::beg);

  size_t num_entries = (file_size - 0x100) / 2;
  if (num_entries > 65536)
    num_entries = 65536;

  g_wbfs_bat.resize(num_entries);
  for (size_t i = 0; i < num_entries; ++i) {
    uint16_t entry;
    file->read(reinterpret_cast<char *>(&entry), 2);
    g_wbfs_bat[i] = ((entry >> 8) & 0xFF) | ((entry << 8) & 0xFF00);
  }

  g_disc_file = file;
  g_disc_is_wbfs = true;
  if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
    std::cout << "[HLE IOS] Opened WBFS: " << path
              << " block_size=" << g_wbfs_block_size << std::endl;
  }
  return true;
}

static void init_iso(const std::filesystem::path &path) {
  g_disc_file = std::make_shared<std::ifstream>(path, std::ios::binary);
  if (g_disc_file->is_open()) {
    g_disc_is_wbfs = false;
    if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
      std::cout << "[HLE IOS] Opened ISO: " << path << std::endl;
    }
  }
}

static std::shared_ptr<std::ifstream> get_disc_file() {
  if (!g_disc_file) {
    auto &cfg = Config::get();
    std::filesystem::path game_dir(cfg.game_dir);
    std::filesystem::path p;

    p = game_dir / "disc.iso";
    if (std::filesystem::exists(p)) {
      init_iso(p);
      return g_disc_file;
    }
    p = game_dir / "game.iso";
    if (std::filesystem::exists(p)) {
      init_iso(p);
      return g_disc_file;
    }
    p = game_dir.parent_path() / "game.iso";
    if (std::filesystem::exists(p)) {
      init_iso(p);
      return g_disc_file;
    }
    p = game_dir.parent_path() / "disc.iso";
    if (std::filesystem::exists(p)) {
      init_iso(p);
      return g_disc_file;
    }

    if (std::filesystem::exists(game_dir)) {
      for (const auto &entry : std::filesystem::directory_iterator(game_dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".wbfs") {
          if (init_wbfs(entry.path()))
            return g_disc_file;
        }
      }
    }
    if (std::filesystem::exists(game_dir.parent_path())) {
      for (const auto &entry :
           std::filesystem::directory_iterator(game_dir.parent_path())) {
        if (entry.is_regular_file() && entry.path().extension() == ".wbfs") {
          if (init_wbfs(entry.path()))
            return g_disc_file;
        }
      }
    }
  }
  return g_disc_file;
}

static void read_disc_data(uint8_t *dst, uint64_t offset, uint32_t length) {
  
  auto &vd = VirtualDisc::get();
  if (!vd.valid())
    vd.init(Config::get().game_dir);
  if (vd.valid() && vd.read(offset, length, dst))
    return;

  auto file = get_disc_file();
  if (!file || !file->is_open()) {
    std::memset(dst, 0, length);
    return;
  }

  if (!g_disc_is_wbfs) {
    file->seekg(offset);
    file->read(reinterpret_cast<char *>(dst), length);
  } else {
    uint32_t done = 0;
    while (done < length) {
      uint64_t block_idx = (offset + done) / g_wbfs_block_size;
      uint32_t block_off = (offset + done) % g_wbfs_block_size;
      uint32_t chunk =
          std::min<uint32_t>(length - done, g_wbfs_block_size - block_off);

      if (block_idx < g_wbfs_bat.size() && g_wbfs_bat[block_idx] != 0) {
        uint64_t phys =
            (uint64_t)g_wbfs_bat[block_idx] * g_wbfs_block_size + block_off;
        file->seekg(phys);
        file->read(reinterpret_cast<char *>(dst + done), chunk);
      } else {
        std::memset(dst + done, 0, chunk);
      }
      done += chunk;
    }
  }
}

namespace nwii {
namespace runtime {

struct PendingCallback {
  uint32_t callback;
  uint32_t arg1;
  uint32_t arg2;
};

static std::vector<PendingCallback> g_pending_callbacks;



} 
} 

static void di_read_internal(nwii::runtime::MMU *mmu, uint32_t inbuf, uint32_t outbuf,
                             uint32_t callback, uint32_t userdata,
                             bool is_async, uint32_t out_size = 0) {
  
  uint32_t cmd = 0, transferSize = 0, addr = 0, length = 0;
  uint64_t offset = 0;

  uint32_t ipc_ptr = phys_to_virt(inbuf);

  if (ipc_ptr >= 0x80000000 && ipc_ptr < 0x94000000) {
    uint32_t raw_cmd = mmu->read32(ipc_ptr + 0x00);
    cmd = raw_cmd >> 24; 
    if (cmd == 1) {
      cmd = 0x12; 
    } else if (cmd == 0) {
      
      if (raw_cmd == 0x20)
        cmd = 0x20;
    }

    transferSize = mmu->read32(ipc_ptr + 0x04);
    addr = mmu->read32(ipc_ptr + 0x08);

    uint32_t val10 = mmu->read32(ipc_ptr + 0x10);
    uint32_t val14 = mmu->read32(ipc_ptr + 0x14);

    if (nwii::runtime::Config::get().platform ==
        nwii::runtime::Platform::GameCube) {
      offset = ((uint64_t)val14) << 2; 
    } else {
      
      offset = (((uint64_t)(val10 & 0xFFFF) << 32) | val14) << 2;
    }

    length = mmu->read32(ipc_ptr + 0x18);
  }
  
  if (addr == 0 && outbuf != 0) {
      addr = outbuf;
  }

  if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
    std::cout << "[HLE IOS] DI_Read" << (is_async ? "Async" : "") << ": inbuf=0x"
              << std::hex << inbuf << " cmd=0x" << cmd
              << " transferSize=" << std::dec << transferSize << " addr=0x"
              << std::hex << addr << " cb=0x" << callback << " offset=0x"
              << offset << " length=" << std::dec << length << " outbuf=0x" << std::hex << outbuf << std::endl;
  }

  bool use_defaults =
      (cmd != 0x20 && cmd != 0x12 && cmd != 0x95 && cmd != 0x71 && cmd != 0x72 && cmd != 0x96 && cmd != 0xe3) || (offset > 0x1FFFFFFFFFFULL);

  if (use_defaults) {
    if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
      std::cout << "[HLE IOS] DI_Read: Using defaults (invalid structure)"
                << std::endl;
    }
    cmd = 0x20;
    transferSize = 2;
    offset = 0;
    length = 0x440;
  }

  uint32_t buf_ptr = phys_to_virt(addr);
  uint64_t total = (uint64_t)transferSize * 2048;
  if (length > 0 && length < total)
    total = length;
  if (total == 0 && length > 0)
    total = length;
  if (total == 0)
    total = 0x440;
  
  if (out_size > 0 && total > out_size)
    total = out_size;
  // Bound host allocations and bulk copies; the hardware DI path uses the
  // same limit.
  if (total > 0x4000000)
    total = 0x4000000;
  const uint32_t total_length = (uint32_t)total;

  if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
    std::cout << "[HLE IOS] DI_Read final: offset=0x" << std::hex
              << (uint32_t)offset << " total_length=" << std::dec << total_length
              << " buf_ptr=0x" << std::hex << buf_ptr << std::dec << std::endl;
  }

  auto file = get_disc_file();
  bool success = false;
  uint32_t bytes_read = 0;
  bool have_media = (file && file->is_open()) || VirtualDisc::get().valid();

  if (have_media && buf_ptr != 0 && total_length > 0) {
    // get_ptr() only validates the first byte; a bulk copy must stay inside
    // one contiguous RAM region or it runs past the backing vector.
    uint8_t* dst = mmu->range_is_ram(buf_ptr, total_length)
                       ? mmu->get_ptr(buf_ptr)
                       : nullptr;
    if (dst) {
      read_disc_data(dst, (uint32_t)offset, total_length);
      bytes_read = total_length;
      success = true;
    } else {
      std::vector<uint8_t> temp(total_length);
      read_disc_data(temp.data(), (uint32_t)offset, total_length);
      bytes_read = total_length;
      for (uint32_t i = 0; i < bytes_read; i++)
        mmu->write8(buf_ptr + i, temp[i]);
      success = true;
    }
    std::cout << "[DI] Read " << bytes_read << " bytes" << std::endl;
  } else if (buf_ptr != 0) {
    if (offset == 0) {
      const std::string& gid = Config::get().game_id;
      for (uint32_t i = 0; i < total_length; i++) mmu->write8(buf_ptr + i, 0);
      for (int i = 0; i < (int)gid.size() && i < 4; i++)
        mmu->write8(buf_ptr + i, (uint8_t)gid[i]);
      mmu->write32(buf_ptr + 0x18, 0x5D1C9EA3);
      std::cout << "[DI] Faked disc header (" << gid << ")" << std::endl;
      success = true;
      bytes_read = total_length;
    } else {
      
      std::cout << "[DI] No disc file, zeroing out read buffer of size " << total_length << std::endl;
      for (uint32_t i = 0; i < total_length; i++) mmu->write8(buf_ptr + i, 0);
      success = true;
      bytes_read = total_length;
    }
  }
}

void di_read_internal_shared(nwii::runtime::MMU* mmu, uint32_t inbuf, uint32_t outbuf,
                              uint32_t callback, uint32_t userdata, bool is_async,
                              uint32_t out_size) {
    di_read_internal(mmu, inbuf, outbuf, callback, userdata, is_async, out_size);
}

extern "C" {
void IOS_Open(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_open(ctx);
}

void IOS_OpenAsync(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_open_async(ctx);
}

void IOS_Close(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_close(ctx);
}

void IOS_Read(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_read(ctx);
}

void IOS_Write(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_write(ctx);
}

void IOS_Ioctl(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_ioctl(ctx);
}

void IOS_Ioctlv(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_ioctlv(ctx);
}

void iosAlloc(CPUContext &ctx) {
  uint32_t heap_id = ctx.gpr[3];
  uint32_t size = ctx.gpr[4];
  uint32_t align = ctx.gpr[5];
  uint32_t ptr = ios_guest_alloc(ctx, size, align, heap_id);
  if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
    std::cout << "[HLE IOS] iosAlloc: heap=" << heap_id << " size=" << size
              << " align=" << align << " -> ptr=0x" << std::hex << ptr << " LR=0x" << ctx.lr << std::dec
              << std::endl;
  }
  ctx.gpr[3] = ptr;
  ctx.pc = ctx.lr;
}


void iosFree(CPUContext &ctx) {
  uint32_t heap_id = ctx.gpr[3];
  uint32_t ptr = ctx.gpr[4];
  if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
    std::cout << "[HLE IOS] iosFree: heap=" << heap_id << " ptr=0x" << std::hex
              << ptr << " LR=0x" << ctx.lr << std::dec << std::endl;
  }
  ctx.gpr[3] = 0; 
  ctx.pc = ctx.lr;
}

void IOS_IoctlAsync(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_ioctl_async(ctx);
}

void IOS_IoctlvAsync(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_ioctlv_async(ctx);
}

void IOS_Seek(CPUContext &ctx) {
  if (Config::get().platform == Platform::GameCube) {
    ctx.gpr[3] = -1;
    ctx.pc = ctx.lr;
    return;
  }
  int32_t fd = (int32_t)ctx.gpr[3];
  int32_t offset = (int32_t)ctx.gpr[4];
  int32_t whence = (int32_t)ctx.gpr[5];

  int32_t result = IOSKernel::get().seek(ctx, fd, offset, whence);
  ctx.gpr[3] = result;
  ctx.pc = ctx.lr;
}

void IOS_CloseAsync(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_close_async(ctx);
}

void IOS_ReadAsync(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_read_async(ctx);
}

void IOS_WriteAsync(CPUContext &ctx) {
    nwii::runtime::platform::IPlatform::get().ios_write_async(ctx);
}

void IOS_SeekAsync(CPUContext &ctx) {
  if (Config::get().platform == Platform::GameCube) {
    ctx.gpr[3] = -1;
    ctx.pc = ctx.lr;
    return;
  }
  int32_t fd = (int32_t)ctx.gpr[3];
  int32_t offset = (int32_t)ctx.gpr[4];
  int32_t whence = (int32_t)ctx.gpr[5];
  uint32_t callback = ctx.gpr[6];
  uint32_t userdata = ctx.gpr[7];

  int32_t result = IOSKernel::get().seek(ctx, fd, offset, whence);

  if (valid_callback(callback)) {
    ctx.queue_callback(callback, result, userdata);
  }

  ctx.gpr[3] = IPC_OK;
  ctx.pc = ctx.lr;
}

} 

namespace nwii {
namespace runtime {
extern MMU *g_mmu;
}
} 

extern "C" int32_t handle_ios_ipc(CPUContext& ctx, uint32_t request_addr) {
  if (!nwii::runtime::g_mmu)
    return 0;

  

  uint32_t virt_addr = request_addr;
  if (virt_addr < 0x01800000) {
    virt_addr |= 0x80000000;
  } else if (virt_addr >= 0x10000000 && virt_addr < 0x14000000) {
    virt_addr = (virt_addr & 0x03FFFFFF) | 0x90000000;
  }

  // IOS IPC request layout (Dolphin IOS::HLE):
  
  uint32_t cmd = nwii::runtime::g_mmu->read32(virt_addr);
  int32_t result = IPC_OK;

  if (cmd == 1) { 
    
    uint32_t path_addr = nwii::runtime::g_mmu->read32(virt_addr + 0x0C);
    uint32_t mode = nwii::runtime::g_mmu->read32(virt_addr + 0x10);
    
    if (path_addr < 0x01800000)
      path_addr |= 0x80000000;
    else if (path_addr >= 0x10000000 && path_addr < 0x14000000)
      path_addr = (path_addr & 0x03FFFFFF) | 0x90000000;

    std::string path;
    for (int i = 0; i < 64; ++i) {
      char c = (char)ctx.mmu.read8(path_addr + i);
      if (c == '\0') break;
      path += c;
    }
    result = IOSKernel::get().open(ctx, path, mode);
    if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
      std::cout << "[HW IPC] Open path='" << path << "' -> fd=" << result << "\n";
    }
  } else if (cmd == 2) { 
    uint32_t fd = ctx.mmu.read32(virt_addr + 0x08);
    result = IOSKernel::get().close(ctx, fd);
  } else if (cmd == 3) { 
    uint32_t fd = ctx.mmu.read32(virt_addr + 0x08);
    uint32_t buf = ctx.mmu.read32(virt_addr + 0x0C);
    uint32_t len = ctx.mmu.read32(virt_addr + 0x10);
    result = IOSKernel::get().read(ctx, fd, buf, len);
  } else if (cmd == 4) { 
    uint32_t fd = ctx.mmu.read32(virt_addr + 0x08);
    uint32_t buf = ctx.mmu.read32(virt_addr + 0x0C);
    uint32_t len = ctx.mmu.read32(virt_addr + 0x10);
    result = IOSKernel::get().write(ctx, fd, buf, len);
  } else if (cmd == 5) { 
    uint32_t fd = ctx.mmu.read32(virt_addr + 0x08);
    int32_t offset = (int32_t)ctx.mmu.read32(virt_addr + 0x0C);
    int32_t whence = (int32_t)ctx.mmu.read32(virt_addr + 0x10);
    result = IOSKernel::get().seek(ctx, fd, offset, whence);
  } else if (cmd == 6) { 
    uint32_t fd = ctx.mmu.read32(virt_addr + 0x08);
    uint32_t ioctl_cmd = ctx.mmu.read32(virt_addr + 0x0C);
    uint32_t in_buf = ctx.mmu.read32(virt_addr + 0x10);
    uint32_t in_size = ctx.mmu.read32(virt_addr + 0x14);
    uint32_t out_buf = ctx.mmu.read32(virt_addr + 0x18);
    uint32_t out_size = ctx.mmu.read32(virt_addr + 0x1C);

    if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
      std::cout << "[HW IPC] Ioctl fd=" << fd << " cmd=0x" << std::hex << ioctl_cmd << std::dec << "\n";
    }

    IpcRequest req{};
    req.fd = fd;
    req.req_addr = virt_addr;
    req.ioctl_cmd = ioctl_cmd;
    req.in_buf = in_buf;
    req.in_size = in_size;
    req.out_buf = out_buf;
    req.out_size = out_size;
    result = IOSKernel::get().ioctl(ctx, req);
  } else if (cmd == 7) { 
    uint32_t fd = ctx.mmu.read32(virt_addr + 0x08);
    uint32_t ioctl_cmd = ctx.mmu.read32(virt_addr + 0x0C);
    uint32_t arg_in = ctx.mmu.read32(virt_addr + 0x10);
    uint32_t arg_out = ctx.mmu.read32(virt_addr + 0x14);
    uint32_t arg_array = ctx.mmu.read32(virt_addr + 0x18);

    IpcRequest req{};
    req.cmd = cmd;
    req.fd = fd;
    req.req_addr = virt_addr;
    req.ioctl_cmd = ioctl_cmd;
    req.arg_cnt_in = arg_in;
    req.arg_cnt_out = arg_out;

    if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
      std::cout << "[HW IPC] Parsed IOCTLV fd=" << fd << " cmd=" << std::hex << ioctl_cmd << std::dec 
                << " in=" << arg_in << " out=" << arg_out << "\n";
    }

    for (uint32_t i = 0; i < arg_in + arg_out; i++) {
        IoctlvVector vec;
        vec.addr = ctx.mmu.read32(arg_array + i * 8);
        vec.len = ctx.mmu.read32(arg_array + i * 8 + 4);
        req.ioctlv_vecs.push_back(vec);
    }

    result = IOSKernel::get().ioctlv(ctx, req);
  }

  if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
    std::cout << "[HW IPC] cmd=" << cmd << " virt=0x" << std::hex << virt_addr
              << " -> result=" << (int32_t)result << std::dec << std::endl;
  }

  if (result != -0x70000001) { 
      nwii::runtime::g_mmu->write32(virt_addr + 4, (uint32_t)(int32_t)result);
  }
  return result;
}

namespace nwii {
namespace runtime {

void init_ipc_client(CPUContext &ctx) {
  IOSKernel::get().init();
  nwii::runtime::devices::register_all();
}

bool handle_syscall(CPUContext &ctx) {
  uint32_t syscall_id = ctx.gpr[0];
  uint32_t old_pc = ctx.pc; 

  switch (syscall_id) {
  case 0x61:
    IOS_Open(ctx);
    break;
  case 0x62:
    IOS_Close(ctx);
    break;
  case 0x63:
    IOS_Read(ctx);
    break;
  case 0x64:
    IOS_Write(ctx);
    break;
  case 0x65:
    IOS_Seek(ctx);
    break;
  case 0x66:
    IOS_Ioctl(ctx);
    break;
  case 0x67:
    IOS_Ioctlv(ctx);
    break;
  case 0x68:
    IOS_OpenAsync(ctx);
    break;
  case 0x69:
    IOS_CloseAsync(ctx);
    break;
  case 0x6A:
    IOS_ReadAsync(ctx);
    break;
  case 0x6B:
    IOS_IoctlAsync(ctx);
    break;
  case 0x6C:
    IOS_IoctlvAsync(ctx);
    break;
  default:

    
    if (process_pending_callbacks(ctx))
      return true;
    break;
  }

  ctx.pc = old_pc; 
  return false;
}

} 
} 

#include "runtime/cpu_context.h"

namespace nwii::runtime {



bool g_ipc_reply_pending = false;


static constexpr uint32_t CALLBACK_STACK_TOP_DEFAULT = 0x816F0000;

static inline uint32_t get_callback_stack_top() {
    uint32_t v = Config::get().game_profile.callback_stack_top;
    return v ? v : CALLBACK_STACK_TOP_DEFAULT;
}

void hle_drive_thread_queue(CPUContext& ctx) {
    
}



static void hle_save_context_to_guest(CPUContext &ctx, uint32_t c) {
  if (s_env_dbg_save()) {
    std::cout << "[Save] c=0x" << std::hex << c << " pc=0x" << ctx.pc
              << " r1=0x" << ctx.gpr[1]
              << " d4=0x" << ctx.mmu.read32(0x800000D4)
              << " saved=0x" << ctx.dispatch_saved_ctx
              << " cur=0x" << ctx.mmu.read32(0x800000E4) << std::dec << "\n";
  }
  if (s_env_dbg_ctx()) {
    static int n = 0;
    if (n++ < 100)
      std::cout << "[SaveCtx] c=0x" << std::hex << c << " pc=0x" << ctx.pc
                << " lr=0x" << ctx.lr << " r1=0x" << ctx.gpr[1]
                << " depth=" << std::dec << ctx.callback_depth
                << " in_cb=" << (int)ctx.in_callback
                << " dispatch_saved=0x" << std::hex << ctx.dispatch_saved_ctx
                << std::dec << "\n";
  }
  if (s_env_dbg_loadctx()) {
      if (ctx.pc < 0x80000000u || ctx.pc >= 0x806aa7e0u) {
          std::cout << "[DbgHleSave] BAD pc=0x" << std::hex << ctx.pc
                    << " lr=0x" << ctx.lr << " c=0x" << c << std::dec
                    << "\n";
      }
  }
  if (s_env_sample()) {
      static int n = 0;
      if (n++ < 40)
          std::cout << "[CtxSave] #" << n << " ctx=0x" << std::hex << c
                    << " srr0<=0x" << ctx.pc << " msr=0x" << ctx.msr
                    << " lr=0x" << ctx.lr << std::dec << "\n";
  }
  for (int i = 0; i < 32; i++)
    ctx.mmu.write32(c + i * 4, ctx.gpr[i]);

  

  ctx.mmu.write16(c + 0x1A2, ctx.mmu.read16(c + 0x1A2) | 0x0002);
  uint32_t cr_val = 0;
  for (int i = 0; i < 8; i++) {
    cr_val |= (ctx.cr[i].lt ? 8u : 0) << (28 - i * 4);
    cr_val |= (ctx.cr[i].gt ? 4u : 0) << (28 - i * 4);
    cr_val |= (ctx.cr[i].eq ? 2u : 0) << (28 - i * 4);
    cr_val |= (ctx.cr[i].so ? 1u : 0) << (28 - i * 4);
  }
  ctx.mmu.write32(c + 0x80, cr_val);
  ctx.mmu.write32(c + 0x84, ctx.lr);
  ctx.mmu.write32(c + 0x88, ctx.ctr);
  ctx.mmu.write32(c + 0x8C, ctx.xer);
  for (int i = 0; i < 32; i++) {
    uint64_t d;
    std::memcpy(&d, &ctx.fpr[i], 8);
    ctx.mmu.write64(c + 0x90 + i * 8, d);
  }
  ctx.mmu.write32(c + 0x194, ctx.fpscr);
  // The dispatcher resolves the return sentinel before accepting an interrupt
  // or reschedule; only real guest PCs may be saved as continuations.
  ctx.mmu.write32(c + 0x198, ctx.pc);
  ctx.mmu.write32(c + 0x19C, ctx.msr); 
  for (int i = 0; i < 8; i++)
    ctx.mmu.write32(c + 0x1A4 + i * 4, ctx.gqr[i]);
  for (int i = 0; i < 32; i++) {
    uint64_t d;
    std::memcpy(&d, &ctx.ps1[i], 8);
    ctx.mmu.write64(c + 0x1C8 + i * 8, d);
  }
}


static bool hle_load_context_from_guest(CPUContext &ctx) {
  if (s_env_dbg_ctx()) {
    static int n = 0;
    if (n++ < 100)
      std::cout << "[LoadCtx] in pc=0x" << std::hex << ctx.pc
                << " d4=0x" << ctx.mmu.read32(0x800000D4)
                << " r1_before=0x" << ctx.gpr[1] << std::dec << "\n";
  }
  uint32_t c = ctx.mmu.read32(0x800000D4);
  if (c == 0)
    return false;
  for (int i = 0; i < 32; i++)
    ctx.gpr[i] = ctx.mmu.read32(c + i * 4);
  uint32_t cr_val = ctx.mmu.read32(c + 0x80);
  for (int i = 0; i < 8; i++) {
    uint32_t nib = (cr_val >> (28 - i * 4)) & 0xF;
    ctx.cr[i].lt = (nib & 8) != 0;
    ctx.cr[i].gt = (nib & 4) != 0;
    ctx.cr[i].eq = (nib & 2) != 0;
    ctx.cr[i].so = (nib & 1) != 0;
  }
  ctx.lr = ctx.mmu.read32(c + 0x84);
  ctx.ctr = ctx.mmu.read32(c + 0x88);
  ctx.xer = ctx.mmu.read32(c + 0x8C);
  for (int i = 0; i < 32; i++) {
    uint64_t d = ctx.mmu.read64(c + 0x90 + i * 8);
    std::memcpy(&ctx.fpr[i], &d, 8);
  }
  ctx.fpscr = ctx.mmu.read32(c + 0x194);
  for (int i = 0; i < 8; i++)
    ctx.gqr[i] = ctx.mmu.read32(c + 0x1A4 + i * 4);
  for (int i = 0; i < 32; i++) {
    uint64_t d = ctx.mmu.read64(c + 0x1C8 + i * 8);
    std::memcpy(&ctx.ps1[i], &d, 8);
  }
  ctx.pc = ctx.mmu.read32(c + 0x198);
  ctx.msr = ctx.mmu.read32(c + 0x19C);

  

  
  ctx.mmu.write16(c + 0x1A2, ctx.mmu.read16(c + 0x1A2) & ~0x0002);
  if (s_env_dbg_save()) {
    std::cout << "[Load] c=0x" << std::hex << c << " -> pc=0x" << ctx.pc
              << " lr=0x" << ctx.lr << " r1=0x" << ctx.gpr[1] << std::dec << "\n";
  }
  nwii::runtime::perf::context_restores.fetch_add(1,
                                                  std::memory_order_relaxed);
  return true;
}

int g_trace_after_dec = 0;

// Address of the scheduler's static idle context (`IdleContext`, see
// __OSThreadInit: OSClearContext(&IdleContext)).
static constexpr uint32_t IDLE_CONTEXT = 0x80718650u;

// True when __OSCurrentContext names a context that is guaranteed to stay
// alive across the whole dispatch: either the running thread's embedded
// OSContext or the static IdleContext.
//
// DecrementerExceptionCallback publishes a *temporary* context on its own
// stack (OSSetCurrentContext(r1+8)) while it invokes the alarm handler. If an
// interrupt were dispatched while that context is current, the host would save
// 0x2C8 bytes into a stack frame; if the frame dies before the matching
// restore, the context is stale and the next save lands on whatever now
// occupies those addresses (in practice the live SelectThread frame, which is
// what corrupted the scheduler stack). Defer instead: the source stays
// pending and is taken as soon as the callback restores a stable context.
static bool dispatch_context_is_stable(const CPUContext &ctx) {
  uint32_t c = ctx.mmu.read32(0x800000D4);
  if (c == 0)
    return false;
  if (c == IDLE_CONTEXT)
    return true;
  return c == ctx.mmu.read32(0x800000E4);
}

static void dbg_disp(const char *kind, uint32_t handler, uint32_t c,
                     const CPUContext &ctx) {
  if (!s_env_dbg_save())
    return;
  std::cout << "[Disp] " << kind << " handler=0x" << std::hex << handler
            << " ctx=0x" << c << " pc=0x" << ctx.pc << " msr=0x" << ctx.msr
            << " cur=0x" << ctx.mmu.read32(0x800000E4)
            << " saved=0x" << ctx.dispatch_saved_ctx << std::dec << "\n";
}


static thread_local uint64_t s_last_poll_inst = 0;
// A synthetic IOS completion runs in interrupt context. Keep the guest
// scheduler disabled until the callback returns, as the OS interrupt path
// does; otherwise a callback that wakes a higher-priority thread can abandon
// its own stack before the DVD driver finishes processing the completion.
static thread_local uint32_t s_callback_sched_lock = 0;
static __attribute__((noinline)) bool process_pending_callbacks_slow(CPUContext &ctx);

bool process_pending_callbacks(CPUContext &ctx) {
  // The slow path handles scheduler transitions, idle polling and diagnostics.
  // Ordinary translated code often polls again before its next hardware poll;
  // avoid entering the large dispatcher stack frame in that common case.
  // Keep this predicate in sync with the throttle in the slow path below.
  // The idle PC (0x80006ccc) is included: it is a bare goto loop that polls on
  // every iteration, and its countdown-driven work is wall-clock based now, so
  // throttling it changes nothing the guest can observe (I-029).
  if (ctx.pc != 0 && ctx.pc != 0xFFFFFFFC &&
      !ctx.ext_resched_pending && !s_env_sample() &&
      (ctx.inst_count - s_last_poll_inst) < 2048) {
    const bool dec_is_due = ctx.dec_irq_pending &&
        ((ctx.read_timebase() - ctx.dec_written_tb) >= ctx.dec_value);
    if (!dec_is_due && !ctx.vblank_pending &&
        nwii::runtime::hw::pi_intsr.load(std::memory_order_relaxed) == 0 &&
        ctx.pending_cb_count.load(std::memory_order_relaxed) == 0)
      return false;
  }
  return process_pending_callbacks_slow(ctx);
}

static __attribute__((noinline)) bool process_pending_callbacks_slow(CPUContext &ctx) {
  // NWII_MIPS_CAP: bound guest instruction throughput here because this slow
  // path is entered at most once per ~2048 retired instructions (see the
  // 2048-instruction throttle above). Throttling in the generated code would
  // tax every instruction; sleeping in the poll path costs nothing and the
  // idle spin is just as rate-limited as real work. No-op unless configured.
  ctx.mips_throttle();

  if (s_env_sample()) {
    static uint64_t sample_n = 0;
    if ((++sample_n % 20000) == 0) {
      std::cout << "[Sample] pc=0x" << std::hex << ctx.pc << " lr=0x" << ctx.lr
                << " r3=0x" << ctx.gpr[3] << " r1=0x" << ctx.gpr[1]
                << " in_cb=" << std::dec << (int)ctx.in_callback
                << " depth=" << ctx.callback_depth
                << " bk=" << ctx.backup_stack.size()
                << " saved=0x" << std::hex << ctx.dispatch_saved_ctx
                << " cur=0x" << ctx.mmu.read32(0x800000E4)
                     << " d4=0x" << ctx.mmu.read32(0x800000D4) << " msr=0x" << ctx.msr << " imr=0x" << nwii::runtime::hw::pi_intmr.load() << " isr=0x" << nwii::runtime::hw::pi_intsr.load()
                     << " runq=0x" << (ctx.gpr[13] >= 0x80000000u ? ctx.mmu.read32(ctx.gpr[13] - 24944) : 0u)
                     << " pcb=" << ctx.pending_cb_count.load(std::memory_order_relaxed)
                     << " stable=" << (dispatch_context_is_stable(ctx) ? 1 : 0)
                     << std::dec << "\n";
    }
  }

  // SOJE41 idle thread spins at 0x80006ccc. If any higher-priority thread is ready
  // (RunQueueBits has non-idle threads ready), flag a reschedule request.
  if (ctx.pc == 0x80006ccc && ctx.gpr[13] >= 0x80000000u) {
    uint32_t runq = ctx.mmu.read32(ctx.gpr[13] - 24944);
    if (runq & ~1u) {
      ctx.ext_resched_pending = true;
    }
  }

  static uint32_t g_resched_addr = []() -> uint32_t {
    const char *e = std::getenv("NWII_RESCHED");
    if (e) return (uint32_t)std::strtoul(e, nullptr, 16);
    return 0x8009DD90; // Default for SOJE41 __OSReschedule
  }();

  // Restore a pending dispatch before asking the guest scheduler to run.
  // At the sentinel the live registers still belong to the handler, not the
  // selected thread, so they cannot be saved as that thread's context.
  if (ctx.ext_resched_pending && g_resched_addr && !ctx.in_callback &&
      ctx.pc == 0 && ctx.dispatch_saved_ctx == 0 &&
      dispatch_context_is_stable(ctx)) {
    return hle_load_context_from_guest(ctx);
  }
  if (ctx.ext_resched_pending && g_resched_addr && !ctx.in_callback &&
      (ctx.msr & 0x8000u) != 0 &&
      ctx.pc != 0 && ctx.pc != 0xFFFFFFFC && ctx.dispatch_saved_ctx == 0 &&
      dispatch_context_is_stable(ctx)) {
    uint32_t current_ctx = ctx.mmu.read32(0x800000D4);
    // SOJE41's SelectThread(0) returns immediately when the current thread is
    // running and no higher-priority thread is queued, so saving and restoring
    // a full OSContext for it is wasted work on every audio interrupt. Check
    // that case first and only run the guest scheduler when it can actually
    // pick a different thread. Other games, a remapped reschedule entry, or a
    // non-running context fall through to the normal path.
    //
    // Thread-struct offsets (OSThread state +0x2C8, priority +0x2D0) and the
    // RunQueueBits offset below are the RVL_SDK layout already assumed by the
    // reschedule probe earlier in this function.
    bool no_switch = false;
    // Cached: this runs on every reschedule and the id is fixed for the
    // session. Doing the std::string comparison inline cost 9.4% of all
    // samples on the A53.
    static const bool s_is_soje41 = [] {
      return nwii::runtime::Config::get().game_id == "SOJE41";
    }();
    if (s_is_soje41 &&
        g_resched_addr == 0x8009DD90 &&
        current_ctx == ctx.mmu.read32(0x800000E4) &&
        ctx.gpr[13] >= 0x80006170u && ctx.gpr[13] < 0x81800000u &&
        ctx.mmu.read16(current_ctx + 0x2C8) == 2) {
      const uint32_t priority = ctx.mmu.read32(current_ctx + 0x2D0);
      const uint32_t ready = ctx.mmu.read32(ctx.gpr[13] - 24944);
      // A set bit N in RunQueueBits means a thread with priority N is ready;
      // the highest-priority ready thread therefore wins when the current
      // thread's priority is at or above the lowest set bit.
      no_switch = priority < 32 && priority <= std::countl_zero(ready);
    }
    // A no-switch decision completes this interrupt's reschedule request too.
    // Leaving it pending repeats the guest run-queue lookup on every poll.
    ctx.ext_resched_pending = false;
    if (!no_switch) {
      hle_save_context_to_guest(ctx, current_ctx);
      ctx.dispatch_saved_ctx = current_ctx;
      ctx.gpr[3] = 0;
      ctx.lr = 0xFFFFFFFC;
      ctx.pc = g_resched_addr;
      nwii::runtime::perf::reschedules.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
  }

  if (ctx.pc == 0xFFFFFFFC && !ctx.in_callback) {
    if (s_callback_sched_lock) {
      const uint32_t lock = s_callback_sched_lock;
      s_callback_sched_lock = 0;
      ctx.mmu.write32(lock, ctx.mmu.read32(lock) - 1);
      ctx.ext_resched_pending = true;
    }
    if (ctx.dispatch_saved_ctx) {
      if (s_env_dbg_ctx()) {
        static int n = 0;
        if (n++ < 100)
          std::cout << "[RestoreDisp] saved=0x" << std::hex
                    << ctx.dispatch_saved_ctx << " current_thread=0x"
                    << ctx.mmu.read32(0x800000E4) << " pc=0x" << ctx.pc
                    << " lr=0x" << ctx.lr << " r1=0x" << ctx.gpr[1]
                    << " bk=" << std::dec << ctx.backup_stack.size()
                    << "\n";
      }
      ctx.mmu.write32(0x800000D4, ctx.dispatch_saved_ctx);
      // Restore the thread that was interrupted, not the callback's issuer.
      ctx.mmu.write32(0x800000E4, ctx.dispatch_saved_ctx);
      ctx.dispatch_saved_ctx = 0;
    }
    if (hle_load_context_from_guest(ctx)) {
      static uint32_t restore_count = 0;
      restore_count++;
      if (s_env_dbg_ctx()) {
        static int n = 0;
        bool bad = (ctx.pc < 0x80004000u || ctx.pc >= 0x806aa7e0u ||
                    ctx.gpr[1] < 0x80000000u || ctx.lr < 0x80000000u);
        if (bad && n++ < 200)
          std::cout << "[BADRESTORE] #" << std::dec << restore_count
                    << " pc=0x" << std::hex << ctx.pc << " lr=0x" << ctx.lr
                    << " r1=0x" << ctx.gpr[1] << " srr0=0x" << ctx.srr0
                    << " msr=0x" << ctx.msr << std::dec << "\n";
      }
      if (ctx.pc == 0 || (restore_count % 64) == 1) {
          if (s_env_debug()) std::cout << "[HLE PI] Context restore #" << std::dec << restore_count
                    << " pc=0x" << std::hex << ctx.pc << " r1=0x" << ctx.gpr[1]
                    << " msr=0x" << ctx.msr << std::dec << "\n";
      }
      return true;
    }
    // No current guest context is available yet. Keep the sentinel out of
    // interrupt and callback saves until the dispatcher can resolve it.
    return false;
  }

  // Fast path: if not at a thread context switch (0xFFFFFFFC), throttle hardware
  // polling and interrupt scanning to periodic intervals.
  //
  // The RVL idle thread (0x80006ccc) is included. It is a bare goto loop that
  // calls this on every iteration - 33.5 M polls/s measured, 96.7% of all polls,
  // and 51% of emulator-thread samples - so leaving it unthrottled meant the
  // whole body ran at full rate for no benefit (I-029).
  //
  // It used to be excluded because the poll body drove per-call countdowns:
  // ipc_tick() decremented a 5/50 counter and di_tick() another one, so the
  // interrupt delay was measured in poll calls and throttling stretched it in
  // real time. Both are wall-clock deadlines now, so the rate no longer changes
  // when the interrupt fires and the throttle is safe.
  if (ctx.pc != 0xFFFFFFFC && ctx.pc != 0) {
    if ((ctx.inst_count - s_last_poll_inst) < 2048) {
      bool dec_is_due = ctx.dec_irq_pending && ((ctx.read_timebase() - ctx.dec_written_tb) >= ctx.dec_value);
      if (!dec_is_due && !ctx.vblank_pending &&
          (nwii::runtime::hw::pi_intsr.load(std::memory_order_relaxed) == 0) &&
          (ctx.pending_cb_count.load(std::memory_order_relaxed) == 0)) {
        return false;
      }
    }
    s_last_poll_inst = ctx.inst_count;
  }



  if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG) &&
      (ctx.inst_count % 20000000) == 0) {
      if (true) {
      std::cout << "[Heartbeat] PC: 0x" << std::hex << ctx.pc << " LR: 0x" << ctx.lr
                << " intmr=0x" << nwii::runtime::hw::pi_intmr.load()
                << " intsr=0x" << nwii::runtime::hw::pi_intsr.load()
                << " msr=0x" << ctx.msr
                << " dec_h=0x" << ctx.mmu.read32(0x80003020) << "\n";
      {
          std::cout << "  [ExcTable]";
          for (int i = 0; i < 16; i++) {
              uint32_t h = ctx.mmu.read32(0x80003000 + i * 4);
              if (h) std::cout << " " << i << ":0x" << std::hex << h << std::dec;
          }
          std::cout << "\n";
      }
      }

      
      
      auto dump_thread = [&](uint32_t th, const char *tag) {
          uint16_t state = ctx.mmu.read16(th + 0x2C8);
          uint32_t prio = ctx.mmu.read32(th + 0x2D0);
          uint32_t wqueue = ctx.mmu.read32(th + 0x2DC);
          uint32_t srr0 = ctx.mmu.read32(th + 0x198);
          uint32_t slr = ctx.mmu.read32(th + 0x84);
          std::cout << "  [" << tag << "] 0x" << std::hex << th << " state=" << state
                    << " prio=" << std::dec << prio << " waitq=0x" << std::hex
                    << wqueue << " srr0=0x" << srr0 << " lr=0x" << slr;
          
          uint32_t sp = ctx.mmu.read32(th + 4);
          for (int f = 0; f < 6 && sp != 0 && sp < 0x94000000; ++f) {
              uint32_t ret = ctx.mmu.read32(sp + 4);
              if (ret) std::cout << " <-0x" << std::hex << ret;
              sp = ctx.mmu.read32(sp);
          }
          std::cout << std::dec << "\n";
      };
      
      {
          static uint32_t peek_addr = 0, peek_words = 8;
          static bool peek_parsed = false;
          if (!peek_parsed) {
              peek_parsed = true;
              if (const char *env = std::getenv("NWII_PEEK")) {
                  peek_addr = (uint32_t)std::strtoul(env, nullptr, 16);
                  if (const char *c = std::strchr(env, ','))
                      peek_words = (uint32_t)std::strtoul(c + 1, nullptr, 10);
              }
          }
          if (peek_addr) {
              std::cout << "  [Peek 0x" << std::hex << peek_addr << "]";
              for (uint32_t i = 0; i < peek_words; i++)
                  std::cout << " " << ctx.mmu.read32(peek_addr + i * 4);
              std::cout << std::dec << "\n";
          }
      }
      uint32_t cur = ctx.mmu.read32(0x800000E4);
      if (cur) dump_thread(cur, "CurThread");
      uint32_t th = ctx.mmu.read32(0x800000DC);
      int guard = 0;
      while (th != 0 && guard++ < 16) {
          if (th != cur) dump_thread(th, "Thread");
          th = ctx.mmu.read32(th + 0x2FC);
      }
  }

  
  
  if (ctx.pc == 0) {
      static uint64_t idle_hits = 0;
      if (++idle_hits == 200000) {
          std::cout << "[IDLE] no runnable thread. intmr=0x" << std::hex
                    << nwii::runtime::hw::pi_intmr << " intsr=0x"
                    << nwii::runtime::hw::pi_intsr << " dec_armed="
                    << std::dec << ctx.dec_irq_pending << "\n";
          uint32_t cur = ctx.mmu.read32(0x800000E4);
          uint32_t th = ctx.mmu.read32(0x800000DC);
          int guard = 0;
          while (th != 0 && guard++ < 24) {
              uint16_t state = ctx.mmu.read16(th + 0x2C8);
              uint32_t prio = ctx.mmu.read32(th + 0x2D0);
              uint32_t wq = ctx.mmu.read32(th + 0x2DC);
              uint32_t srr0 = ctx.mmu.read32(th + 0x198);
              std::cout << "  [IdleThread] 0x" << std::hex << th
                        << (th == cur ? "*" : " ") << " state=" << std::dec
                        << state << " prio=" << prio << " waitq=0x" << std::hex
                        << wq << " srr0=0x" << srr0 << std::dec << "\n";
              th = ctx.mmu.read32(th + 0x2FC);
          }
      }
  }

  nwii::runtime::hw::ipc_tick();

  
  nwii::runtime::hw::di_tick();
  nwii::runtime::hw::cp_process_fifo();

  if (ctx.vblank_pending) {
      ctx.vblank_pending = false;
      nwii::runtime::hw::vi_trigger_interrupt();
      hle_drive_thread_queue(ctx);
  }

  // VI must run at the field rate (~59.94 Hz), independent of how fast the
  // host can render. The main loop used to be the only vblank source, so on
  // heavy scenes the guest received VI at the render rate (~40 Hz) and every
  // frame-based timer (game clock, animation) ran slow. Drive it from the
  // wall clock here, in the CPU thread's poll path.
  //
  // This uses the same cheap wall clock as read_timebase() rather than
  // steady_clock::now(): the poll body runs per branch, and a vDSO clock read
  // here was the second-most expensive symbol in this function (I-033).
  // One counter read serves both the VI gate (raw wall ticks) and the console
  // timebase (event scheduler). They were three separate
  // mrs cntvct_el0 reads a few microseconds apart, and this body runs on every
  // poll: 42% of the function's self time on the VM testbed.
  const uint64_t now_wall = CPUContext::wall_ticks();
  {
      static const uint64_t s_vi_period =
          CPUContext::wall_ticks_per_sec() * 16683 / 1000000; // 59.94 Hz
      static uint64_t next_vi = CPUContext::wall_ticks();
      const uint64_t now = now_wall;
      if (now >= next_vi) {
          next_vi = now + s_vi_period;
          if ((nwii::runtime::hw::pi_intmr.load() & 0x00000100) &&
              !ctx.in_callback) {
              nwii::runtime::hw::vi_trigger_interrupt(true);
              hle_drive_thread_queue(ctx);
          }
      }
  }

  if (ctx.in_callback && ctx.pc == 0xFFFFFFFC) {
    // The generated dispatcher owns the callback backup and must unwind it
    // before another event is allowed to save the CPU state.
    return false;
  }

  if (ctx.in_callback) {
    if (s_env_sample() && (nwii::runtime::hw::pi_intsr & 0x00004000)) {
        static uint64_t n = 0;
        if ((n++ % 100000) == 0)
            std::cout << "[IPC] irq pending but in_callback pc=0x" << std::hex
                      << ctx.pc << " lr=0x" << ctx.lr << " depth="
                      << std::dec << ctx.callback_depth << "\n";
    }
    return false;
  }

  // Periodically raise VI (PI_INTSR bit 8 = 0x100, Dolphin INT_CAUSE_VI)

  

  

  

  

  
  
  {
      static bool vi_registered = false;
      if (!vi_registered) {
          vi_registered = true;

          
          uint64_t vi_period = ctx.tb_freq / 60;
          if (vi_period == 0) vi_period = 500000;
          nwii::runtime::EventScheduler::get().schedule_recurring(
              vi_period, [](CPUContext& c, uint64_t) {
                  uint32_t vi_h = c.mmu.read32(0x800030A0);
                  bool vi_unmasked = (nwii::runtime::hw::pi_intmr & 0x100) &&
                                     (vi_h != 0 && vi_h != 0xFFFFFFFF);
                  if (vi_unmasked && !c.in_callback &&
                      !(nwii::runtime::hw::pi_intsr & 0x100) &&
                      (c.dispatch_saved_ctx == 0 || c.mmu.read32(0x800000E4) == 0)) {
                      nwii::runtime::hw::vi_trigger_interrupt();
                  }
              });
      }
      nwii::runtime::EventScheduler::get().advance(ctx, ctx.timebase_from_wall(now_wall));
  }

  
  // Do not start a new interrupt dispatch while a previous one is still in
  // flight (the handler re-enabled EE and an interrupt arrived). A single
  // dispatch_saved_ctx slot cannot represent nesting: a nested save would
  // clobber the outer resume point and can write 0x2C8 bytes into a stack
  // context whose frame is already gone. Leave the source pending instead;
  // it will be taken as soon as the outer handler returns.
  if (ctx.dec_expired() && (ctx.msr & 0x8000) && !ctx.in_callback &&
      ctx.dispatch_saved_ctx == 0 && dispatch_context_is_stable(ctx)) {
      ctx.dec_irq_pending = false; 
      if (s_env_sample()) {
          static uint32_t df = 0;
          if (df++ < 12)
              std::cout << "[DECfire] #" << df << " pc=0x" << std::hex << ctx.pc
                        << " lr=0x" << ctx.lr << " inst=" << std::dec
                        << ctx.inst_count << "\n";
          extern int g_trace_after_dec;
          if (df == 1) g_trace_after_dec = 300;
      }

      

      
      if (nwii::runtime::log_on(nwii::runtime::LOG_DEBUG)) {
      static uint32_t dcount = 0;
      if ((dcount++ % 500) == 0) {
          uint32_t cur = ctx.mmu.read32(0x800000E4);
          uint32_t th = ctx.mmu.read32(0x800000DC);
          std::cout << "[Sched] cur=0x" << std::hex << cur << std::dec << "\n";
          int guard = 0;
          while (th != 0 && guard++ < 24) {
              uint16_t state = ctx.mmu.read16(th + 0x2C8);
              uint32_t prio = ctx.mmu.read32(th + 0x2D0);
              uint32_t wq = ctx.mmu.read32(th + 0x2DC);
              uint32_t srr0 = ctx.mmu.read32(th + 0x198);
              std::cout << "  th=0x" << std::hex << th << (th==cur?"*":" ")
                        << " state=" << std::dec << state << " prio=" << prio
                        << " waitq=0x" << std::hex << wq << " srr0=0x" << srr0
                        << std::dec << "\n";

              

              if (wq >= 0x80000000u && wq < 0x81800000u &&
                  s_env_sample()) {
                  std::cout << "    wq[-2..5]:" << std::hex;
                  for (int i = -2; i < 6; ++i)
                      std::cout << " " << ctx.mmu.read32(wq + i * 4);
                  std::cout << std::dec << "\n";
              }
              th = ctx.mmu.read32(th + 0x2FC);
          }
      }
      }
      uint32_t dec_handler = ctx.mmu.read32(0x80003000 + 8 * 4);
      uint32_t current_ctx = ctx.mmu.read32(0x800000D4);
      if (dec_handler != 0 && dec_handler != 0xFFFFFFFF && current_ctx != 0) {
          hle_save_context_to_guest(ctx, current_ctx);
          ctx.dispatch_saved_ctx = current_ctx;
          ctx.srr0 = ctx.pc;
          ctx.srr1 = ctx.msr;
          ctx.msr &= ~0x8000;
          ctx.gpr[3] = 8;           
          ctx.gpr[4] = current_ctx; 

          
          
          ctx.lr = 0xFFFFFFFC;
          ctx.pc = dec_handler;
          dbg_disp("dec", dec_handler, current_ctx, ctx);
          longjmp(ctx.exception_jmp_buf, 1);
      }
  }

  // active_ints is pi_intsr & effective_intmr, so when pi_intsr is clear no
  // interrupt can be delivered and the three handler-table reads below cannot
  // change that. Reading them costs three guest memory accesses on every full
  // poll, and the guest spends most polls with nothing pending.
  const uint32_t pending_ints = nwii::runtime::hw::pi_intsr;
  uint32_t active_ints = 0;
  if (pending_ints != 0) {
    uint32_t effective_intmr = nwii::runtime::hw::pi_intmr;
    uint32_t vi_h = ctx.mmu.read32(0x800030A0);
    if (vi_h != 0 && vi_h != 0xFFFFFFFF) {
        effective_intmr |= 0x100;
    }
    uint32_t cp_h = ctx.mmu.read32(0x80003040 + 17 * 4);
    if (cp_h != 0 && cp_h != 0xFFFFFFFF) {
        effective_intmr |= 0x800;
    }
    uint32_t ipc_h = ctx.mmu.read32(0x80003040 + 27 * 4);
    if (ipc_h != 0 && ipc_h != 0xFFFFFFFF) {
        effective_intmr |= 0x4000;
    }
    active_ints = pending_ints & effective_intmr;
  }

  
  if (active_ints != 0 && (ctx.msr & 0x8000) &&
      ctx.dispatch_saved_ctx == 0 && !ctx.in_callback &&
      dispatch_context_is_stable(ctx)) {

      

      
      
      bool sched_disabled = false;
      uint32_t r13 = ctx.gpr[13];
      uint32_t lock_off = nwii::runtime::Config::get().game_profile.sched_lock_offset;
      if (lock_off != 0 && r13 >= 0x80200000u && r13 < 0x81800000u) {
          uint32_t lock_addr = r13 - lock_off;
          if (lock_addr >= 0x80000000u && lock_addr < 0x82000000u) {
              uint32_t lock_val = ctx.mmu.read32(lock_addr);

              sched_disabled = (lock_val > 0 && lock_val < 256);
          }
      }
      bool handler_in_flight = (ctx.dispatch_saved_ctx != 0);

      

      
      bool use_new_path =
          (nwii::runtime::Config::get().game_profile.ext_interrupt_dispatch != 0);

      

      
      bool idle = (ctx.mmu.read32(0x800000E4) == 0);

      

      

      if (use_new_path && (handler_in_flight || (!idle && sched_disabled))) {
          
          if (s_env_sample()) {
              static uint64_t defer_count = 0;
              if ((++defer_count % 500000) == 0)
                  std::cout << "[HLE PI] int deferred: sched_disabled="
                            << sched_disabled << " in_flight=" << handler_in_flight
                            << " pc=0x" << std::hex << ctx.pc << std::dec << "\n";
          }
      } else {

          
          static uint32_t s_dispatch_addr = 0xFFFFFFFF; 
          if (s_dispatch_addr == 0xFFFFFFFF) {
              
              uint32_t from_cfg = nwii::runtime::Config::get().game_profile.ext_interrupt_dispatch;
              if (from_cfg != 0) {
                  s_dispatch_addr = from_cfg;
                  std::cout << "[HLE PI] __OSDispatchInterrupt from config: 0x"
                            << std::hex << s_dispatch_addr << std::dec << "\n";
              } else {

                  
                  s_dispatch_addr = 0;
              }
          }

          if (s_dispatch_addr != 0) {

              

              

              

              

              ctx.srr0 = ctx.pc;
              ctx.srr1 = ctx.msr;

              // NOTE: __OSCurrentContext (0x800000D4) may legitimately hold any
              // address. The OS publishes a temporary OSContext on the stack
              // while it runs alarm handlers (DecrementerExceptionCallback does
              // OSSetCurrentContext(r1+8)), and the scheduler publishes the
              // static IdleContext while idling. The hardware exception entry
              // saves the interrupted registers into whatever context is
              // current, so mirror that instead of second-guessing the value.
              uint32_t current_ctx = ctx.mmu.read32(0x800000D4);
              if (current_ctx == 0) {
                  if (s_env_dbg_ctx()) {
                      static int n = 0;
                      if (n++ < 20)
                          std::cout << "[PI Defer] no valid ctx pc=0x" << std::hex << ctx.pc << std::dec << "\n";
                  }
                  return false;
              }

              hle_save_context_to_guest(ctx, current_ctx);

              
              ctx.gpr[3] = 0x04;
              
              ctx.gpr[4] = current_ctx;

              
              ctx.msr &= ~0x8000u; 

              
              
              ctx.lr = 0xFFFFFFFC;
              ctx.pc = s_dispatch_addr;

              if (s_env_sample()) {
                  static uint32_t dc = 0;
                  if ((dc++ % 1000) == 0)
                      std::cout << "[HLE PI] -> __OSDispatchInterrupt #" << std::dec
                                << dc << " pc=0x" << std::hex << ctx.pc
                                << " cur=0x" << ctx.mmu.read32(0x800000E4)
                                << std::dec << "\n";
              }

              longjmp(ctx.exception_jmp_buf, 1);

          } else {

              
              int os_intr = -1;
              uint32_t bit_to_clear = 0;
              
              if      (active_ints & 0x00000800) { os_intr = 17; bit_to_clear = 0x00000800; }
              else if (active_ints & 0x00000100) { os_intr = 24; bit_to_clear = 0x00000100; } 
              else if (active_ints & 0x00000004) { os_intr = 21; bit_to_clear = 0x00000004; } 
              else if (active_ints & 0x00000008) { os_intr = 20; bit_to_clear = 0x00000008; } 
              else if (active_ints & 0x00004000) { os_intr = 27; bit_to_clear = 0x00004000; }

              else if (active_ints & 0x00000040) { os_intr = nwii::runtime::hw::dsp_pending_os_interrupt(); bit_to_clear = 0x00000040; } 
              else if (active_ints & 0x00000020) { os_intr =  8; bit_to_clear = 0x00000020; } 
              else if (active_ints & 0x00000400) { os_intr = 19; bit_to_clear = 0x00000400; } 
              else if (active_ints & 0x00000200) { os_intr = 18; bit_to_clear = 0x00000200; } 


              if (os_intr != -1) {
                  uint32_t handler = ctx.mmu.read32(0x80003040 + os_intr * 4);

                  if (handler != 0 && handler != 0xFFFFFFFF) {
                      if (s_env_sample() && (os_intr == 24 || os_intr == 17)) {
                          static int vn = 0, cpn = 0;
                          if (os_intr == 24 && vn++ < 5)
                              std::cout << "[VIdisp] #" << vn << " handler=0x"
                                        << std::hex << handler << " pc=0x"
                                        << ctx.pc << std::dec << "\n";
                          if (os_intr == 17 && cpn++ < 10)
                              std::cout << "[CPdisp] #" << cpn << " handler=0x"
                                        << std::hex << handler << " pc=0x"
                                        << ctx.pc << std::dec << "\n";
                      }
                      
                      static uint32_t vi_dispatch_count = 0;
                      if (os_intr != 24 && (vi_dispatch_count++ % 256) == 0) {
                          if (s_env_debug()) std::cout << "[HLE PI] Dispatching interrupt "
                                    << std::dec << os_intr << " to handler 0x"
                                    << std::hex << handler << " r1=0x"
                                    << ctx.gpr[1] << " pc=0x" << ctx.pc
                                    << std::dec << std::endl;
                      }
                      if (s_env_sample()) {
                          static uint64_t census[32] = {0};
                          static uint64_t total = 0;
                          if (os_intr >= 0 && os_intr < 32) census[os_intr]++;
                          if ((++total % 2000) == 0) {
                              std::cout << "[IntCensus]";
                              for (int i = 0; i < 32; ++i)
                                  if (census[i])
                                      std::cout << " " << std::dec << i
                                                << ":" << census[i];
                              std::cout << "\n";
                          }
                      }
                      uint32_t current_ctx = ctx.mmu.read32(0x800000D4);
                      if (current_ctx == 0) {
                          if (s_env_sample()) {
                              static int n = 0;
                              if (n++ < 4)
                                  std::cout << "[HLE PI] int " << std::dec
                                            << os_intr << " deferred: no current context\n";
                          }
                          return false;
                      }
                      {
                          // See the note above: any value of __OSCurrentContext
                          // is legitimate here (stack temp context or
                          // IdleContext). Save into it like the hardware does.
                          // Enter the guest exception stub and let the guest's
                          // own __OSDispatchInterrupt / __OSUnlockScheduler /
                          // __OSReschedule / OSLoadContext run. The host-side
                          // direct-handler path is racy: it can leave a READY
                          // thread unqueued and the idle thread spinning
                          // forever (intermittent boot stall). Opt out with
                          // NWII_NO_PI_EXC for comparison.
                          static const bool s_via_exc =
                              std::getenv("NWII_NO_PI_EXC") == nullptr ||
                              std::getenv("NWII_PI_VIA_EXC") != nullptr;
                          // Use the faithful exception entry only while the
                          // guest is parked (idle loop / idle thread). That is
                          // where a lost wakeup strands READY threads and
                          // deadlocks the game (boot stalls, random gameplay
                          // hangs). During active rendering keep the legacy
                          // direct dispatch: the exception stub perturbs frame
                          // pacing and makes 2D UI composite stale positions.
                          const uint32_t cur_th = ctx.mmu.read32(0x800000E4);
                          const bool idle_thread =
                              cur_th != 0 &&
                              ctx.mmu.read32(cur_th + 0x2D0) == 31 &&
                              ctx.mmu.read16(cur_th + 0x2C8) == 2;
                          if (s_via_exc && (ctx.pc == 0x80006CCC || idle_thread)) {
                              // Faithful path: enter the guest's exception-4
                              // stub (0x8009B3D0) which finishes saving the
                              // registers and calls __OSDispatchInterrupt. The
                              // guest then runs the handler, __OSUnlockScheduler,
                              // __OSReschedule and OSLoadContext itself, so no
                              // host-side reschedule injection is needed and no
                              // handler frame is left on the interrupted stack.
                              // The PI cause bit must stay set: __OSDispatchInterrupt
                              // derives the interrupt number from it.
                              hle_save_context_to_guest(ctx, current_ctx);
                              ctx.dispatch_saved_ctx = 0;
                              ctx.srr0 = ctx.pc;
                              ctx.srr1 = ctx.msr;
                              ctx.msr &= ~0x8000u;
                              ctx.gpr[3] = 4;
                              ctx.gpr[4] = current_ctx;
                              ctx.lr = 0xFFFFFFFC;
                              ctx.pc = 0x8009B3D0;
                              dbg_disp("pi-exc", 0x8009B3D0, current_ctx, ctx);
                              longjmp(ctx.exception_jmp_buf, 1);
                          }
                          nwii::runtime::hw::pi_intsr &= ~bit_to_clear;
                          ctx.mmu.clear_reservation();
                          hle_save_context_to_guest(ctx, current_ctx);
                          ctx.dispatch_saved_ctx = current_ctx;
                          ctx.srr0 = ctx.pc;
                          ctx.srr1 = ctx.msr;
                          ctx.msr &= ~0x8000u; 
                          ctx.gpr[3] = os_intr;
                          ctx.gpr[4] = current_ctx;
                          ctx.lr = 0xFFFFFFFC;
                          ctx.pc = handler;
                          ctx.ext_resched_pending = true;
                          dbg_disp("pi", handler, current_ctx, ctx);
                          longjmp(ctx.exception_jmp_buf, 1);
                      }
                  } else {
                      // No handler registered for this PI cause. Hardware still
                      // latches/acknowledges it in INTSR, so clear it here.
                      // Leaving it pending starves every lower-priority cause:
                      // a stale VI bit (0x100) with no handler permanently
                      // blocks the IPC reply IRQ (0x4000), which hangs the first
                      // async IOS call (ES close) during boot.
                      nwii::runtime::hw::clear_pi_interrupt(bit_to_clear);
                      if (s_env_debug()) {
                          static int null_warn_count = 0;
                          if (null_warn_count++ < 3)
                              std::cout << "[HLE PI] Handler for interrupt "
                                        << std::dec << os_intr
                                        << " is NULL; acknowledged and dropped."
                                        << std::endl;
                      }
                  }
              }
          } 
      } 
  } else if (nwii::runtime::hw::pi_intsr != 0) {
      
  }

  if ((ctx.msr & 0x8000) == 0)
    return false;

  if (ctx.dispatch_saved_ctx != 0)
    return false;

  if (ctx.pending_cb_count.load(std::memory_order_relaxed) == 0)
    return false;

  if (!dispatch_context_is_stable(ctx)) {
    // A callback queued while a temporary current-context was published can
    // otherwise be deferred forever: if the CPU has reached the idle thread,
    // that temporary frame is gone and nothing will restore a stable context.
    // Publish the idle thread's own context and take the callback now.
    if (ctx.pc == 0x80006ccc) {
      uint32_t cur = ctx.mmu.read32(0x800000E4);
      if (cur != 0)
        ctx.mmu.write32(0x800000D4, cur);
    }
    if (!dispatch_context_is_stable(ctx))
      return false;
  }

  CallbackInfo cb;
  {
    std::lock_guard<std::mutex> lock(ctx.cb_mutex);
    if (ctx.pending_callbacks.empty())
      return false;
    cb = ctx.pending_callbacks.front();
    ctx.pending_callbacks.pop();
    ctx.pending_cb_count.fetch_sub(1, std::memory_order_relaxed);
  }

  if (s_env_sample()) {
    std::cout << "[HLE Callback] Dispatching cb=0x" << std::hex << cb.cb_addr
              << " arg1=0x" << cb.arg1 << " arg2=0x" << cb.arg2 << " from PC=0x"
              << ctx.pc << " LR=0x" << ctx.lr << " r1=0x" << ctx.gpr[1]
              << std::dec << std::endl;
  }

  uint32_t current_ctx = ctx.mmu.read32(0x800000D4);
  uint32_t dispatch_ctx = current_ctx;
  // A callback queued by the main thread can be picked up while the idle
  // thread is current. Running it against the idle context leaves the issuing
  // thread blocked after its wakeup; dispatch against the issuer instead.
  if (ctx.pc == 0x80006ccc && cb.thread != 0 && cb.thread != current_ctx) {
    dispatch_ctx = cb.thread;
    // OSGetCurrentThread() reads 0x800000E4, not 0x800000D4. The IOS callback
    // must see the issuing thread, otherwise its wakeup lands on the idle
    // thread and the main thread stays blocked. The idle context is still the
    // one saved and restored around the callback.
    ctx.mmu.write32(0x800000E4, dispatch_ctx);
  }
  if (s_env_dbg_ctx()) {
    static int n = 0;
    if (n++ < 100)
      std::cout << "[CbCall] current_ctx=0x" << std::hex << current_ctx
                << " dispatch_ctx=0x" << dispatch_ctx
                << " thread=0x" << cb.thread
                << " cb=0x" << cb.cb_addr << " pc=0x" << ctx.pc
                << " lr=0x" << ctx.lr << " r1=0x" << ctx.gpr[1]
                << " depth=" << std::dec << ctx.callback_depth
                << " bk=" << ctx.backup_stack.size() << "\n";
  }
  if (current_ctx != 0) {

    if (nwii::runtime::Config::get().game_id == "SOJE41" &&
        ctx.gpr[13] >= 0x80006178u && ctx.gpr[13] < 0x81800000u) {
      s_callback_sched_lock = ctx.gpr[13] - 0x6178;
      ctx.mmu.write32(s_callback_sched_lock,
                      ctx.mmu.read32(s_callback_sched_lock) + 1);
    }

    hle_save_context_to_guest(ctx, current_ctx);
    ctx.dispatch_saved_ctx = current_ctx;

    ctx.srr0 = ctx.pc;
    ctx.srr1 = ctx.msr;
    ctx.msr &= ~0x8000; 

    ctx.gpr[3] = cb.arg1;
    ctx.gpr[4] = cb.arg2;

    ctx.lr = 0xFFFFFFFC;
    ctx.pc = cb.cb_addr;
    dbg_disp("cb-gctx", cb.cb_addr, current_ctx, ctx);
    longjmp(ctx.exception_jmp_buf, 1);
  }

  CPUContext::BackupState bk;
  bk.gpr = ctx.gpr;
  bk.fpr = ctx.fpr;
  bk.ps1 = ctx.ps1;
  bk.cr  = ctx.cr;
  bk.lr  = ctx.lr;
  bk.ctr = ctx.ctr;
  bk.xer = ctx.xer;
  bk.pc  = ctx.pc;
  bk.srr0 = ctx.srr0;
  bk.srr1 = ctx.srr1;
  bk.msr = ctx.msr;
  bk.fpscr = ctx.fpscr;
  bk.gqr = ctx.gqr;
  bk.sprg = ctx.sprg;
  ctx.backup_stack.push(bk);

  ctx.in_callback = true;
  ctx.callback_depth++;

  ctx.gpr[3] = cb.arg1;
  ctx.gpr[4] = cb.arg2;

  uint32_t cb_stack_top = get_callback_stack_top() - (ctx.callback_depth - 1) * 4096;
  ctx.gpr[1] = cb_stack_top - 16;
  ctx.mmu.write32(ctx.gpr[1], 0);
  ctx.mmu.write32(ctx.gpr[1] + 4, 0xFFFFFFFC);

  ctx.lr = 0xFFFFFFFC;
  ctx.pc = cb.cb_addr;
  dbg_disp("cb-stack", cb.cb_addr, 0, ctx);
  longjmp(ctx.exception_jmp_buf, 1);
}

} 
