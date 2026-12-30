// 运行整个驱动：串口停住、DMA 出错、蓝牙服务断开再连接、队列满。run.sh 对每个情形各运行一次，SHOW=1 时显示驱动的日志
#include "bluetooth_fakes.h"
#include "BluetoothProtocol.h"
#include "../Gts7lPcie/PcieDevice.h"

Scheduler scheduler;
std::vector<std::string> lines;
bool noMemory;
uint8_t shared[8192];
int gIODTPlane;
void *const kernel_task = nullptr;

[[noreturn]] void failed(int line, const std::string &what) {
  printf("第 %d 行：%s（%.3f 秒）\n", line, what.c_str(), static_cast<double>(scheduler.now) / 1e6);
  for (size_t i = lines.size() > 12 ? lines.size() - 12 : 0; i < lines.size(); i++) printf("  %s", lines[i].c_str());
  fflush(stdout);
  _exit(1);
}
unsigned logged(const char *text) { return static_cast<unsigned>(std::count_if(lines.begin(), lines.end(), [&](const auto &line) { return line.find(text) != std::string::npos; })); }

namespace pcie { bool connect() { return true; } bool powered() { return true; } }
extern "C" void gts7l_clock_vote(uint32_t) {}
extern "C" bool gts7l_serial_group_open(void) { return true; }
extern "C" void gts7l_bluetooth_start(void);
bool PE_parse_boot_argn(const char *, void *value, int) { *static_cast<uint32_t *>(value) = 2; return true; }

// 最小的固件和设置文件
asm(R"(.data
.globl gts7l_bluetooth_patch_start, gts7l_bluetooth_patch_end, gts7l_bluetooth_settings_start, gts7l_bluetooth_settings_end
gts7l_bluetooth_patch_start: .byte 1, 0x54, 2, 0
.fill 10, 1, 0
.byte 1
.fill 585, 1, 0x55
gts7l_bluetooth_patch_end: .byte 0
gts7l_bluetooth_settings_start: .byte 2, 46, 0, 0
.byte 2, 0, 6, 0
.fill 14, 1, 0
.byte 17, 0, 3, 0
.fill 11, 1, 0
.byte 27, 0, 1, 0
.fill 9, 1, 0
gts7l_bluetooth_settings_end: .byte 0
.text
)");

// ---- 芯片 ----

typedef std::vector<uint8_t> Bytes;
struct Chip {
  bt_framer in = {};
  bool on = false, fast = false, dead = false;                     // dead：不再回答
  bool scanning = false;                                           // 不断发来 40 字节的事件，直到复位
  unsigned starts = 0, resets = 0, commands = 0, unanswered = 0;   // unanswered：不回答接下来的几次复位
  Bytes refusal;                                                   // 不为空时，用这个事件回答下一次复位，芯片没有真的复位
  uint64_t delay = 200;                                            // 收到命令多久以后回答，微秒
  uint64_t gap = 0;                                                // 一个包发到一半时停顿多久
  std::deque<std::pair<uint64_t, uint8_t>> out;                    // 每个字节什么时候到达
  uint64_t nextScan = 0;

  void say(const Bytes &packet, uint64_t after) {
    uint64_t at = std::max(scheduler.now + after, out.empty() ? 0 : out.back().first);
    for (size_t i = 0; i < packet.size(); i++) out.emplace_back(at += (i == packet.size() / 2 ? gap : 0) + 3, packet[i]);
  }
  void complete(uint16_t opcode, Bytes values, uint64_t after) {
    Bytes event = {4, 0x0e, static_cast<uint8_t>(values.size() + 3), 1, static_cast<uint8_t>(opcode), static_cast<uint8_t>(opcode >> 8)};
    event.insert(event.end(), values.begin(), values.end());
    say(event, after);
  }
  void power(bool to) {
    if (to && !on) { *this = {.on = true, .dead = dead, .starts = starts + 1, .resets = resets, .commands = commands, .unanswered = unanswered, .refusal = refusal, .delay = delay, .gap = gap}; }
    if (!to) { on = scanning = false; out.clear(); }
  }
  void feed(uint8_t byte, bool atFast) {
    if (!on || atFast != fast || !bt_frame(&in, byte) || dead) return;
    const uint8_t *p = in.packet;
    if (p[0] != BT_COMMAND) return;
    const uint16_t opcode = static_cast<uint16_t>(p[1] | p[2] << 8);
    commands++;
    if (opcode == QCA_PATCH && p[4] == QCA_TELL_VERSION) return complete(opcode, {0, 0x19, 12, 0x10, 0, 0, 0, 0x2b, 0x0d, 0, 2, 0, 2, 0x0a, 0x40}, delay);
    if (opcode == QCA_PATCH) { if (p[5] != QCA_SEGMENT) complete(opcode, {0, QCA_SEND}, delay); return; }
    if (opcode == QCA_SPEED) { fast = true; return; }
    if (opcode == BT_READ_VERSION) return complete(opcode, {0, 11, 0, 0, 11, 0x1d, 0, 0xee, 0x5d}, delay);
    if (opcode == BT_RESET && !refusal.empty()) { say(refusal, delay); refusal.clear(); return; }
    if (opcode == BT_RESET) { resets++; scanning = false; if (unanswered) { unanswered--; return; } }
    if (opcode == BT_LE_SCAN) { scanning = p[4]; nextScan = scheduler.now; }
    complete(opcode, {0}, delay);
  }
  void advance() {
    for (; scanning && nextScan <= scheduler.now; nextScan += 3000) { Bytes event(43, 0xee); event[0] = 4; event[1] = BT_LE_EVENT; event[2] = 40; event[3] = 2; say(event, 0); }
  }
} chip;

// ---- 串口引擎 ----

struct Engine {
  bool active = false, fast = false, receiving = false;
  bool stuck = false, busError = false;                            // 对方一直不让发；下一次发送时 DMA 出错
  bool cancels = true, aborts = true, resets = true;               // 这几种停止的办法有没有用
  bool reading = false, busErrorIn = false;                        // 接收的命令正在进行；接收的 DMA 出错，直到它被复位
  bool cancelsIn = true, abortsIn = true, resetsIn = true;
  unsigned reused = 0;                                             // 引擎还在读缓冲区的时候，内容或者命令被改了
  unsigned overlapped = 0;                                         // 接收还没有停下，就又开始一次，或者改了速率
  uint64_t accesses = 0, moment = 0;                               // 时间没有前进时读写了多少次寄存器
  uint32_t status = 0, dma = 0, statusIn = 0, dmaIn = 0, received = 0, length = 0;
  uint64_t done = 0, slow = 0;                                     // slow：每个包多用多少微秒
  Bytes sending;

  void feed(size_t count) { for (size_t i = 0; i < count; i++) chip.feed(sending[i], fast); }
  void stop(uint32_t bit) { if (active) { feed(length / 2); active = false; } status |= bit; }
  void advance() {
    if (moment != scheduler.now) { moment = scheduler.now; accesses = 0; }
    limit(accesses, 10000, "registers without waiting");
    chip.advance();
    if (active && !sending.empty() && memcmp(shared, sending.data(), length)) { reused++; sending.assign(shared, shared + length); }
    if (active && !sending.empty() && !stuck && scheduler.now >= done) {
      if (busError) { dma |= 4; return; }
      active = false; status |= 1; dma |= 1;
      feed(length);
    }
  }
  uint32_t read(unsigned offset) {
    advance();
    switch (offset) {
    case 0x40: return active | reading << 12;
    case 0x68: return 0x203;
    case 0xe28: return 0x20204800;
    case 0x610: return status;
    case 0x640: return statusIn;
    case 0xc40: return dma;
    case 0xd54: return received;
    case 0xd40:
      if (receiving && busErrorIn) {                                // 留下的内容恰好像一个完整的回答
        static const uint8_t rest[] = {4, 0x0e, 4, 1, BT_READ_ADDRESS & 0xff, BT_READ_ADDRESS >> 8, 0};
        memcpy(shared + 4096, rest, received = sizeof rest);
        dmaIn |= 4;
      } else if (receiving && !chip.out.empty() && chip.out.front().first <= scheduler.now) {
        for (received = 0; received < 2048 && !chip.out.empty() && chip.out.front().first <= scheduler.now; chip.out.pop_front()) shared[4096 + received++] = chip.out.front().second;
        receiving = false; dmaIn |= 3;
      }
      return dmaIn;
    default: return 0;
    }
  }
  void write(unsigned offset, uint32_t value) {
    advance();
    switch (offset) {
    case 0x270: if (active) reused++; else length = value; break;
    case 0x600: if (active) reused++; else { active = true; status = 0; sending.clear(); } break;
    case 0x604: if ((value & 4) && cancels) stop(1 << 4); if ((value & 2) && aborts) stop(1 << 5); break;
    case 0x618: status &= ~value; break;
    case 0xc3c: sending.assign(shared, shared + length); done = scheduler.now + slow + length * 10ull * 1000000 / (fast ? 3200000 : 115200); break;
    case 0xc44: dma &= ~value; break;
    case 0xc58: if (resets) { dma |= 8; } break;
    case 0x630: overlapped += reading; reading = true; break;
    case 0x634:
      if ((value & 4) && cancelsIn) { reading = false; statusIn |= 1 << 4; }
      if ((value & 2) && abortsIn) { reading = false; statusIn |= 1 << 5; }
      break;
    case 0x648: statusIn &= ~value; break;
    case 0xd3c: overlapped += receiving; receiving = true; dmaIn = 0; break;
    case 0xd44: dmaIn &= ~value; break;
    case 0xd58: if (resetsIn) { dmaIn |= 8; receiving = busErrorIn = false; } break;
    }
  }
} engine;

uint32_t readRegister(uint64_t address) {
  if (address >= 0x998000 && address < 0x99c000) return engine.read(static_cast<unsigned>(address - 0x998000));
  return address == 0x9c0004 ? 0x20050000 : 0;
}
void writeRegister(uint64_t address, uint32_t value) {
  if (address >= 0x998000 && address < 0x99c000) engine.write(static_cast<unsigned>(address - 0x998000), value);
  if (address == 0x117738) { engine.fast = value == 64; engine.overlapped += engine.reading || engine.receiving; }
  if (address == 0xf54c004) chip.power(value & 2);
}

// ---- 系统的蓝牙服务 ----

kern_ctl_reg control;
errno_t ctl_register(kern_ctl_reg *registration, kern_ctl_ref *out) { control = *registration; *out = nullptr; return 0; }
struct Client { uint32_t unit; std::vector<Bytes> packets; };
std::deque<Client> clients;
errno_t ctl_enqueuedata(kern_ctl_ref, uint32_t unit, void *data, size_t length, uint32_t) {
  const uint8_t *from = static_cast<uint8_t *>(data);
  for (Client &c : clients) if (c.unit == unit) { c.packets.emplace_back(from, from + length); return 0; }
  return EINVAL;
}
void after(double milliseconds) { scheduler.block(scheduler.now + static_cast<uint64_t>(milliseconds * 1000)); }
errno_t join(uint32_t unit) { sockaddr_ctl address = {unit}; clients.push_back({unit, {}}); const errno_t e = control.ctl_connect(nullptr, &address, nullptr); if (e) clients.pop_back(); return e; }
void leave(uint32_t unit) { control.ctl_disconnect(nullptr, unit, nullptr); }
errno_t put(uint32_t unit, const Bytes &bytes) { return control.ctl_send(nullptr, unit, nullptr, new mbuf{bytes}, 0); }
Bytes command(uint16_t opcode, Bytes values = {}) { Bytes c(BT_COMMAND_BYTES); c.resize(bt_command(c.data(), opcode, values.data(), static_cast<uint8_t>(values.size()))); return c; }
unsigned answers(const Client &c, uint16_t opcode) { uint8_t status; return static_cast<unsigned>(std::count_if(c.packets.begin(), c.packets.end(), [&](const Bytes &p) { return bt_answers(p.data(), static_cast<uint32_t>(p.size()), opcode, &status); })); }
unsigned errors(const Client &c) { return static_cast<unsigned>(std::count(c.packets.begin(), c.packets.end(), Bytes{4, 0x10, 1, 0})); }
void boot() {
  gts7l_bluetooth_start();
  after(5000);
  CHECK(logged("interface registered") == 1 && chip.starts == 1);
}

// ---- 情形 ----

void normal() {
  boot();
  CHECK(!join(1) && !put(1, command(BT_RESET)) && !put(1, command(BT_READ_VERSION)));
  after(50);
  CHECK(answers(clients[0], BT_RESET) == 1 && answers(clients[0], BT_READ_VERSION) == 1 && clients[0].packets.size() == 2 && join(2) == EBUSY);
  after(61000);
  CHECK(logged("rounds in a minute") == 1 && chip.starts == 1 && !engine.reused && !engine.overlapped);
}

// 一个包没有发完。芯片只收到一半，所以要重新启动它，并告诉系统；期间不能再碰缓冲区
void unsent(bool bus, bool cancels) {
  boot();
  CHECK(!join(1) && !put(1, command(BT_RESET)));
  after(50);
  engine.stuck = !bus; engine.busError = bus; engine.cancels = cancels;
  for (int i = 0; i < 5; i++) CHECK(!put(1, command(BT_READ_ADDRESS, {static_cast<uint8_t>(i)})));
  after(700);
  CHECK(!engine.reused && !engine.active);
  CHECK(put(1, command(BT_READ_ADDRESS)) == EIO);                  // 已经停用，写入的一方马上知道
  engine.stuck = engine.busError = false; engine.cancels = true;
  after(10000);
  CHECK(chip.starts > 1 && chip.starts <= 4 && errors(clients[0]) == 1 && !answers(clients[0], BT_READ_ADDRESS));
  CHECK(!put(1, command(BT_READ_VERSION)));                        // 恢复以后，同一个连接还能用
  after(50);
  CHECK(answers(clients[0], BT_READ_VERSION) == 1 && !engine.reused);
}

// 引擎和 DMA 停不下来：整个接口停用，不碰缓冲区，也不反复重启芯片。以后好了，有人要用时自己恢复
void unstoppable(bool resets) {
  boot();
  CHECK(!join(1));
  engine.stuck = true; engine.cancels = engine.aborts = resets; engine.resets = !resets;
  CHECK(!put(1, command(BT_READ_ADDRESS)));
  after(8000);
  CHECK(!engine.reused && chip.starts == 1 && errors(clients[0]) == 1 && put(1, command(BT_READ_ADDRESS)) == EIO);
  leave(1);
  for (int i = 0; i < 30; i++) { CHECK(join(2) == ENXIO); after(10000); }
  CHECK(!engine.reused && chip.starts == 1 && logged("restarting the chip") <= 7);
  engine = {};
  CHECK(join(2) == ENXIO);
  after(70000);
  CHECK(!join(3) && !put(3, command(BT_READ_VERSION)));
  after(100);
  CHECK(answers(clients[1], BT_READ_VERSION) == 1 && clients[1].packets.size() == 1);
}

// 接收的 DMA 出错。这一批不能交给系统，而且不知道下一个包从哪里开始，所以也要重新启动芯片。这时可能正好有一个包在发送
void garbled(bool cancels) {
  boot();
  CHECK(!join(1) && !put(1, command(BT_READ_VERSION)));
  after(50);
  CHECK(clients[0].packets.size() == 1);
  engine.slow = 40000; engine.cancelsIn = cancels;
  CHECK(!put(1, command(BT_READ_ADDRESS)));
  after(5);
  CHECK(engine.active);
  engine.busErrorIn = true;
  after(20);
  engine.slow = 0;
  after(10000);
  CHECK(!answers(clients[0], BT_READ_ADDRESS) && !engine.overlapped && !engine.reused);
  CHECK(chip.starts == 2 && errors(clients[0]) == 1);
  CHECK(!put(1, command(BT_READ_VERSION)));
  after(50);
  CHECK(answers(clients[0], BT_READ_VERSION) == 2 && clients[0].packets.size() == 3);
}

// 接收停不下来：DMA 可能还在写缓冲区。不能再开始一次接收，也不能改速率，整个接口停用，以后好了再恢复
void overrun(bool cancels) {
  boot();
  CHECK(!join(1));
  engine.busErrorIn = true; engine.cancelsIn = engine.abortsIn = cancels; engine.resetsIn = false;
  after(8000);
  CHECK(!engine.overlapped && chip.starts == 1 && errors(clients[0]) == 1 && clients[0].packets.size() == 1 && put(1, command(BT_READ_ADDRESS)) == EIO);
  engine.busErrorIn = false; engine.cancelsIn = engine.abortsIn = engine.resetsIn = true;
  after(70000);
  CHECK(!put(1, command(BT_READ_VERSION)));
  after(50);
  CHECK(answers(clients[0], BT_READ_VERSION) == 1 && !engine.overlapped);
}

// 开机时就停不下来：第二次设置速率要报告失败，不能当成已经换好
void speed() {
  engine.cancelsIn = engine.abortsIn = engine.resetsIn = false;
  gts7l_bluetooth_start();
  after(30000);
  CHECK(!engine.overlapped && !logged("interface registered") && logged("not started") == 1);
}

// 每次重启以后很快又出错：每分钟最多重启一轮
void again() {
  boot();
  CHECK(!join(1));
  for (int i = 0; i < 300; i++) { engine.stuck = !put(1, command(BT_READ_ADDRESS)); after(700); engine.stuck = false; after(300); }
  CHECK(!engine.reused && chip.starts > 2 && chip.starts <= 7);
}

// 断开再连接。前一个连接的命令、回答和收到一半的包，后一个都不能见到
void reconnect() {
  boot();
  uint32_t unit = 0;
  for (unsigned wait = 0; wait < 60; wait++) {
    chip.gap = wait % 3 ? 4000 : 0; chip.delay = 3000;
    CHECK(!join(++unit) && !put(unit, command(BT_LE_SCAN, {1, 0})));
    for (int i = 0; i < 6; i++) CHECK(!put(unit, command(BT_READ_ADDRESS)));
    after(wait * 0.7);
    leave(unit);
    if (wait & 1) after(wait % 7);
    CHECK(!join(++unit) && !put(unit, command(BT_READ_VERSION)));
    after(200);
    const Client &next = clients.back();
    CHECK(next.packets.size() == 1 && answers(next, BT_READ_VERSION) == 1);
    leave(unit);
    after(100);
  }
  CHECK(chip.starts == 1);
}

// 断开以后不再发送旧的命令
void abandoned() {
  boot();
  CHECK(!join(1));
  engine.slow = 20000;
  for (int i = 0; i < 50; i++) CHECK(!put(1, command(BT_READ_ADDRESS)));
  after(30);
  leave(1);
  const unsigned before = chip.commands;
  after(2000);
  CHECK(chip.commands <= before + 3);                               // 正在发送的一条，最多还有刚取出的一条，和一条复位
}

// 队列满的时候写入的线程在等。这时连接断开、又有新的连接，旧的内容不能进入新的队列；日志里有最长等了多久
void full() {
  boot();
  CHECK(!join(1));
  engine.slow = 40000;
  const Bytes large = [] { Bytes b(1000, 7); b[0] = 2; b[1] = b[2] = 0; b[3] = 995 & 0xff; b[4] = 995 >> 8; return b; }();
  while (true) { Bytes bytes; for (int i = 0; i < 8; i++) bytes.insert(bytes.end(), large.begin(), large.end()); const uint64_t began = scheduler.now; CHECK(!put(1, bytes)); if (scheduler.now - began > 100000) break; }
  static errno_t late = -1;
  scheduler.start([](void *, int) { late = put(1, Bytes(12000, 1)); });
  after(20);
  CHECK(late == -1);
  leave(1);
  engine.slow = 0;
  CHECK(!join(2) && !put(2, command(BT_READ_VERSION)));
  after(1500);
  CHECK(late == ENOTCONN && clients.back().packets.size() == 1 && answers(clients.back(), BT_READ_VERSION) == 1);
  after(61000);
  const auto line = std::find_if(lines.rbegin(), lines.rend(), [](const auto &l) { return l.find("rounds in a minute") != std::string::npos; });
  unsigned peak = 0, waits = 0, longest = 0;
  CHECK(line != lines.rend() && line->find("its queue") != std::string::npos);
  CHECK(sscanf(line->c_str() + line->find("its queue"), "its queue held up to %u bytes and was full %u times, longest %u ms", &peak, &waits, &longest) == 3);
  CHECK(peak > 24000 && peak <= 32768 && waits >= 2 && longest >= 100 && longest <= 1000);
}

// 重新连接时芯片不回答复位：重启芯片。新的连接还没有开始用，不必知道
void deaf() {
  boot();
  CHECK(!join(1) && !put(1, command(BT_LE_SCAN, {1, 0})));
  after(20);
  chip.unanswered = 1;
  leave(1);
  CHECK(!join(2) && !put(2, command(BT_READ_VERSION)));
  after(6000);
  CHECK(chip.starts == 2 && clients.back().packets.size() == 1 && answers(clients.back(), BT_READ_VERSION) == 1);
}

// 芯片没有复位成功：拒绝，回答里没有结果，或者只说已经开始。这时没有分界，也要重启芯片，不能接着发新的连接的命令
void refused() {
  static const Bytes ways[] = {{4, 0x0e, 4, 1, 3, 0x0c, 0x0c}, {4, 0x0f, 4, 0x0c, 1, 3, 0x0c}, {4, 0x0e, 3, 1, 3, 0x0c}, {4, 0x0f, 4, 0, 1, 3, 0x0c}};
  boot();
  uint32_t unit = 0;
  for (const Bytes &way : ways) {
    const unsigned before = chip.starts, resets = chip.resets;
    CHECK(!join(++unit) && !put(unit, command(BT_LE_SCAN, {1, 0})));
    after(20);
    chip.refusal = way;
    leave(unit);
    CHECK(!join(++unit) && !put(unit, command(BT_READ_VERSION)));
    after(6000);
    CHECK(chip.starts == before + 1 && chip.resets > resets && clients.back().packets.size() == 1 && answers(clients.back(), BT_READ_VERSION) == 1);
    leave(unit);
    after(61000);
  }
}

// 复位没有回答，重启芯片也没有用：已经连上的新连接要知道
void dead() {
  boot();
  CHECK(!join(1));
  chip.dead = true;
  leave(1);
  CHECK(!join(2));
  after(30000);
  CHECK(chip.starts == 4 && errors(clients.back()) == 1 && put(2, command(BT_RESET)) == EIO);
}

void memory() {
  noMemory = true;
  gts7l_bluetooth_start();
  after(5000);
  CHECK(logged("no memory") == 1 && !control.ctl_connect);
}

int main(int, char **arguments) {
  static const struct { const char *name; void (*run)(); } all[] = {
    {"normal", normal}, {"timeout", [] { unsent(false, true); }}, {"bus", [] { unsent(true, true); }}, {"abort", [] { unsent(false, false); }},
    {"busy", [] { unstoppable(false); }}, {"dma", [] { unstoppable(true); }}, {"again", again}, {"reconnect", reconnect}, {"abandoned", abandoned},
    {"garbled", [] { garbled(true); }}, {"garbled-abort", [] { garbled(false); }}, {"overrun", [] { overrun(false); }}, {"overrun-dma", [] { overrun(true); }}, {"speed", speed},
    {"full", full}, {"deaf", deaf}, {"refused", refused}, {"dead", dead}, {"memory", memory},
  };
  for (const auto &one : all) {
    if (arguments[1] && strcmp(arguments[1], one.name)) continue;
    if (!arguments[1]) { printf("%s ", one.name); continue; }
    one.run();
    fflush(stdout);
    _exit(0);
  }
  return 0;
}
