#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "code.hpp"
#include "heap.hpp"

namespace sj::loops {
using U = uint32_t;
using View = Heap::LoopView;
constexpr U kBudget = 4096, kVars = 64, kConstants = 96, kSlots = 192,
            kViews = 16;
struct Frame {
  double data[kSlots];
  View arrays[kViews];
  U remaining, work;
};

// Leaf ABI. Only caller-saved registers are touched. v0/v1 or xmm0/xmm1
// hold expression operands. Fourteen registers hold loop-carried scalars.
// Integer-valued doubles are exact up to the checked signed 31-bit limit.
class Machine {
 public:
  std::vector<uint8_t>& bytes;
  enum Test {
    Always,
    Equal,
    Different,
    Below,
    AboveEqual,
    BelowEqual,
    Above,
    Overflow,
    Unordered
  };
  U pos() const { return U(bytes.size()); }
  void word(U n) {
    for (unsigned i = 0; i < 4; i++) bytes.push_back(uint8_t(n >> (8 * i)));
  }
  static constexpr U registers = 11;
  static U array_offset(U i) {
    return offsetof(Frame, arrays) + i * sizeof(View);
  }

#if defined(__aarch64__)
  // x0 frame, w1 resume PC, w2 index, x3 base, w4 scratch, w5 fuel.
  static U reg(U i) { return i < 6 ? i + 2 : i + 10; }
  void move(U to, U from) { word(0x1e604000 | (from << 5) | to); }
  void memory(U slot, U r, bool store) {
    word((store ? 0xfd000000 : 0xfd400000) | (slot << 10) | r);
  }
  void read32(U offset, U r) { word(0xb9400000 | ((offset / 4) << 10) | r); }
  void write32(U offset, U r) { word(0xb9000000 | ((offset / 4) << 10) | r); }
  void begin() {
    word(0xd503245f);
    read32(offsetof(Frame, remaining), 5);
    word(0x52800006);
  }  // BTI c
  void end() {
    write32(offsetof(Frame, work), 6);
    write32(offsetof(Frame, remaining), 5);
    word(0x2a0103e0);
    word(0xd65f03c0);
  }
  void charge(U n) { word(0x110000c6 | (n << 10)); }
  void resume(U pc) {
    word(0x52800001 | ((pc & 65535) << 5));
    word(0x72a00001 | ((pc >> 16) << 5));
  }
  U jump(Test t) {
    // FCMP uses LO for < and LS for <= on ordered operands.
    static constexpr U cc[] = {14, 0, 1, 3, 2, 9, 8, 6, 6};
    U loc = pos();
    word(0x54000000 | cc[t]);
    return loc;
  }
  void link(U loc, U target) {
    U ins;
    std::memcpy(&ins, bytes.data() + loc, 4);
    ins |= (((target - loc) >> 2) & 0x7ffff) << 5;
    std::memcpy(bytes.data() + loc, &ins, 4);
  }
  void compare() { word(0x1e612000); }
  void low() { word(0x712000bf); }  // cmp w5, #2048
  void decrement() { word(0x710004a5); }
  void math(Op op) {
    if (op == Op::Neg)
      word(0x1e614000);
    else if (op == Op::Call)
      word(0x1e61c000);  // sqrt
    else {
      static constexpr U ops[] = {0x1e612800, 0x1e613800, 0x1e610800,
                                  0x1e611800};
      word(ops[unsigned(op) - unsigned(Op::Add)]);
    }
  }
  U small() {
    word(0x1e780002);  // fcvtzs w2,d0
    word(0x2b020043);  // adds w3,w2,w2
    word(0x1e620040);  // scvtf also canonicalizes integer -0
    return jump(Overflow);
  }
  U bounds(U i) {
    U off = array_offset(i);
    word(0x1e780002);
    read32(off + offsetof(View, count), 4);
    word(0xf9400003 | (((off + offsetof(View, data)) / 8) << 10));
    word(0x6b04005f);
    return jump(AboveEqual);
  }
  U get(View::Layout kind) {
    if (kind == View::Doubles) {
      word(0xfc625860);
      return 0;
    }
    word(kind == View::Bytes ? 0x38624864 : 0xb8625864);
    U guard = 0;
    if (kind == View::Tagged) {
      word(0x7200009f);
      guard = jump(Equal);
      word(0x13017c84);
    }
    word(0x1e620080);
    if (kind == View::Integers) return small();
    return guard;
  }
  U set(View::Layout kind) {
    if (kind == View::Doubles) {
      word(0x9e660024);
      word(0xd374f884);
      word(0x711ffc9f);
      U guard = jump(Equal);  // typed f64 stores must be finite
      word(0xfc225861);
      return guard;
    }
    word(0x1e780024);
    if (kind == View::Bytes) {
      word(0x7103fc9f);
      U guard = jump(Above);
      word(0x38224864);
      return guard;
    }
    if (kind == View::Tagged) {
      word(0x531f7884);
      word(0x32000084);
    }
    word(0xb8225864);
    return 0;
  }
#elif defined(__x86_64__)
  // SysV: rdi frame, eax resume PC, ecx index, rdx base, esi scratch,
  // r8d fuel. Only SSE2 and baseline integer instructions are required.
  static U reg(U i) { return i + 2; }
  void byte(U b) { bytes.push_back(uint8_t(b)); }
  void emit(std::initializer_list<uint8_t> data) {
    bytes.insert(bytes.end(), data);
  }
  void move(U to, U from) {
    if (to >= 8 || from >= 8) byte(0x40 | ((to >> 3) << 2) | (from >> 3));
    emit({0x0f, 0x28});
    byte(0xc0 | ((to & 7) << 3) | (from & 7));
  }
  void memory(U slot, U r, bool store) {
    byte(0xf2);
    if (r >= 8) byte(0x44);
    byte(0x0f);
    byte(store ? 0x11 : 0x10);
    byte(0x87 | ((r & 7) << 3));
    word(slot * 8);
  }
  void begin() {
    emit({0xf3, 0x0f, 0x1e, 0xfa, 0x45, 0x31, 0xc9, 0x44, 0x8b, 0x87});
    word(offsetof(Frame, remaining));
  }
  void end() {
    emit({0x44, 0x89, 0x8f});
    word(offsetof(Frame, work));
    emit({0x44, 0x89, 0x87});
    word(offsetof(Frame, remaining));
    byte(0xc3);
  }
  void charge(U n) {
    if (n < 128) {
      emit({0x41, 0x83, 0xc1});
      byte(n);
    } else {
      emit({0x41, 0x81, 0xc1});
      word(n);
    }
  }
  void resume(U pc) {
    byte(0xb8);
    word(pc);
  }
  U jump(Test t) {
    static constexpr U cc[] = {0, 4, 5, 2, 3, 6, 7, 0, 10};
    if (t == Always)
      byte(0xe9);
    else {
      byte(15);
      byte(0x80 | cc[t]);
    }
    U loc = pos();
    word(0);
    return loc;
  }
  void link(U loc, U target) {
    U delta = target - (loc + 4);
    std::memcpy(bytes.data() + loc, &delta, 4);
  }
  void compare() { emit({0x66, 0x0f, 0x2e, 0xc1}); }
  void low() {
    emit({0x41, 0x81, 0xf8});
    word(kBudget / 2);
  }
  void decrement() { emit({0x41, 0xff, 0xc8}); }
  void math(Op op) {
    if (op == Op::Neg) {
      // Flip the sign bit, including for signed zero.
      emit({0x66, 0x0f, 0x76, 0xc9, 0x66, 0x0f, 0x73, 0xf1, 63, 0x66, 0x0f,
            0x57, 0xc1});
    } else if (op == Op::Call)
      emit({0xf2, 0x0f, 0x51, 0xc0});
    else {
      static constexpr U ops[] = {0x58, 0x5c, 0x59, 0x5e};
      emit({0xf2, 0x0f});
      byte(ops[unsigned(op) - unsigned(Op::Add)]);
      byte(0xc1);
    }
  }
  U small() {
    emit({0xf2, 0x0f, 0x2c, 0xc8, 0x89, 0xca, 0x01, 0xd2, 0xf2, 0x0f, 0x2a,
          0xc1});
    return jump(Overflow);
  }
  U bounds(U i) {
    U off = array_offset(i);
    emit({0xf2, 0x0f, 0x2c, 0xc8, 0x48, 0x8b, 0x97});
    word(off + offsetof(View, data));
    emit({0x3b, 0x8f});
    word(off + offsetof(View, count));
    return jump(AboveEqual);
  }
  U get(View::Layout kind) {
    if (kind == View::Doubles) {
      emit({0xf2, 0x0f, 0x10, 0x04, 0xca});
      return 0;
    }
    if (kind == View::Bytes)
      emit({0x0f, 0xb6, 0x34, 0x0a});
    else
      emit({0x8b, 0x34, 0x8a});
    U guard = 0;
    if (kind == View::Tagged) {
      emit({0x40, 0xf6, 0xc6, 1});
      guard = jump(Equal);
      emit({0xd1, 0xfe});
    }
    emit({0xf2, 0x0f, 0x2a, 0xc6});
    if (kind == View::Integers) return small();
    return guard;
  }
  U set(View::Layout kind) {
    if (kind == View::Doubles) {
      emit({0x66, 0x48, 0x0f, 0x7e, 0xce, 0x48, 0xc1, 0xee, 52, 0x81, 0xe6});
      word(2047);
      emit({0x81, 0xfe});
      word(2047);
      U guard = jump(Equal);
      emit({0xf2, 0x0f, 0x11, 0x0c, 0xca});
      return guard;
    }
    emit({0xf2, 0x0f, 0x2c, 0xf1});
    if (kind == View::Bytes) {
      emit({0x81, 0xfe});
      word(255);
      U guard = jump(Above);
      emit({0x40, 0x88, 0x34, 0x0a});
      return guard;
    }
    if (kind == View::Tagged) emit({0x8d, 0x74, 0x36, 0x01});
    emit({0x89, 0x34, 0x8a});
    return 0;
  }
#endif
  void load(U slot, U r) {
    if (slot < registers)
      move(r, reg(slot));
    else if (slot >= kVars && slot < kVars + 3)
      move(r, reg(registers + slot - kVars));
    else
      memory(slot, r, false);
  }
  void store(U slot) {
    if (slot < registers)
      move(reg(slot), 0);
    else if (slot >= kVars && slot < kVars + 3)
      move(reg(registers + slot - kVars), 0);
    else
      memory(slot, 0, true);
  }
};
}  // namespace sj::loops
