void SMP::tick() {
#ifdef _EE
  timer_pending++;
  ee_cycles++;
#else
  timer0.tick();
  timer1.tick();
  timer2.tick();
#endif

  clock++;
  dsp.clock++;
}

void SMP::tick(unsigned clocks) {
#ifdef _EE
  timer_pending += clocks;
  ee_cycles += clocks;
#else
  timer0.tick(clocks);
  timer1.tick(clocks);
  timer2.tick(clocks);
#endif

  clock += clocks;
  dsp.clock += clocks;
}

void SMP::op_io() {
  tick();
}

void SMP::op_io(unsigned clocks) {
  tick(clocks);
}

uint8 SMP::op_read(uint16 addr) {
  tick();
  if((addr & 0xfff0) == 0x00f0) return mmio_read(addr);
  if(addr >= 0xffc0 && status.iplrom_enable) return iplrom[addr & 0x3f];
  return apuram[addr];
}

void SMP::op_write(uint16 addr, uint8 data) {
  tick();
  if((addr & 0xfff0) == 0x00f0) mmio_write(addr, data);
  apuram[addr] = data;  //all writes go to RAM, even MMIO writes
#ifdef _MIPS_ARCH_R5900
  S9xSmpJitCheckWrite(addr);
#endif
}

uint8 SMP::op_readstack()
{
  tick();
  return apuram[0x0100 | ++regs.sp];
}

void SMP::op_writestack(uint8 data)
{
  tick();
  apuram[0x0100 | regs.sp--] = data;
}

void SMP::op_step() {
  #define op_readpc() op_read(regs.pc++)
  #define op_readdp(addr) op_read((regs.p.p << 8) + ((addr) & 0xff))
  #define op_writedp(addr, data) op_write((regs.p.p << 8) + ((addr) & 0xff), data)
  #define op_readaddr(addr) op_read(addr)
  #define op_writeaddr(addr, data) op_write(addr, data)

  if(opcode_cycle == 0)
  {
#ifdef DEBUGGER
    if (Settings.TraceSMP)
    {
      disassemble_opcode(tmp, regs.pc);
      S9xTraceMessage (tmp);
    }
#endif
    opcode_number = op_readpc();
  }

  switch(opcode_number) {
    #include "core/oppseudo_misc.cpp"
    #include "core/oppseudo_mov.cpp"
    #include "core/oppseudo_pc.cpp"
    #include "core/oppseudo_read.cpp"
    #include "core/oppseudo_rmw.cpp"
  }
}

#ifdef _EE
/* PS2 port: the interpreter loop the port runs (SMP::enter).
 *
 * op_step() above pays, for every bus cycle of every opcode, a call to
 * op_read()/op_write() and four counter updates in tick() - a fifth of
 * the emulator's time on the EE. This is the same interpreter - the very
 * same opcode bodies, included a second time - with the bus accesses
 * inline and the cycles counted in a local, handed to tick() in one go:
 *   - at the end of each step, before the "slice done?" test;
 *   - before anything that can see the time: an access to $f0-$ff (timers
 *     are synced from the cycle count, a DSP access catches the DSP up to
 *     it), and the idle-loop check.
 * Nothing else observes time within a step, so the result is the same
 * state at every point where op_step() would have returned; the host
 * oracle's APU checksums and its --smp-selftest hold it to that. */
uint8 SMP::ee_read_slow(uint16 addr) {
  if((addr & 0xfff0) == 0x00f0) return mmio_read(addr);
  if(addr >= 0xffc0 && status.iplrom_enable) return iplrom[addr & 0x3f];
  return apuram[addr];
}

uint8 SMP::ee_read_slow_tick(uint16 addr, unsigned cyc) {
  tick(cyc);
  if((addr & 0xfff0) == 0x00f0) return mmio_read(addr);
  if(addr >= 0xffc0 && status.iplrom_enable) return iplrom[addr & 0x3f];
  return apuram[addr];
}

void SMP::ee_write_slow_tick(uint16 addr, uint8 data, unsigned cyc) {
  tick(cyc);
  mmio_write(addr, data);
}

void SMP::ee_idle_check_tick(int displacement, unsigned cyc) {
  tick(cyc);
  ee_idle_check(displacement);
}

#ifdef _MIPS_ARCH_R5900
void SMP::ee_enter_jit() {
  bool try_jit = (ps2_smp_jit_enabled != 0);
  while(clock < 0) {
    if(try_jit && opcode_cycle == 0 && clock < -16) {
      if(ps2_smp_jit_exec()) {
        if(clock >= 0) return;
        continue;
      }
      try_jit = false;
    }
    op_step();
  }
}
#endif

#undef op_readpc
#undef op_readdp
#undef op_writedp
#undef op_readaddr
#undef op_writeaddr

void SMP::ee_enter() {
  if(clock >= 0) return;
  if(opcode_cycle != 0) {
    do {
      op_step();
      if(clock >= 0) return;
    } while(opcode_cycle != 0);
  }
#ifdef _MIPS_ARCH_R5900
  if(__builtin_expect(ps2_smp_jit_enabled != 0 || ps2_smp_jit_stat_blocks != 0, 0)) {
    ee_enter_jit();
    return;
  }
#endif

  if(clock >= -6) {
    do {
      op_step();
    } while(clock < 0);
    return;
  }

  uint8 * __restrict__ const ram = apuram;
  unsigned cyc = 0;  /* cycles run, not yet given to tick() */
  int budget = -6 - clock;
  uint32 hi_lim = status.iplrom_enable ? 0xffc0u : 0x10000u;
  uint32 pc_lim = hi_lim - 0x0100u;

  /* Plain RAM: everything but $00f0-$00ff (I/O) and $ffc0- (IPL ROM, when
   * enabled). Direct-page ($0000-$01ff) cannot reach $ffc0, saving a test. */
  auto rd_pc = [&]() __attribute__((always_inline)) -> uint8 {
    uint16 addr = regs.pc++;
    cyc++;
    if(__builtin_expect((uint32)(addr - 0x0100u) < pc_lim, 1))
      return ram[addr];
    if((unsigned)(addr - 0x00f0u) >= 0x10u && (unsigned)addr < hi_lim)
      return ram[addr];
    uint8 v = ee_read_slow_tick(addr, cyc);
    cyc = 0;
    budget = -6 - clock;
    return v;
  };
  auto rd8 = [&](uint16 addr) __attribute__((always_inline)) -> uint8 {
    cyc++;
    if(__builtin_expect((unsigned)(addr - 0x00f0) < 0x10 || (unsigned)addr >= hi_lim, 0)) {
      uint8 v = ee_read_slow_tick(addr, cyc);
      cyc = 0;
      budget = -6 - clock;
      return v;
    }
    return ram[addr];
  };
  auto rd_dp = [&](uint16 addr) __attribute__((always_inline)) -> uint8 {
    cyc++;
    if(__builtin_expect((unsigned)(addr - 0x00f0) < 0x10, 0)) {
      uint8 v = ee_read_slow_tick(addr, cyc);
      cyc = 0;
      budget = -6 - clock;
      return v;
    }
    return ram[addr];
  };
  auto wr8 = [&](uint16 addr, uint8 data) __attribute__((always_inline)) {
    cyc++;
    if(__builtin_expect((unsigned)(addr - 0x00f0) < 0x10, 0)) {
      ee_write_slow_tick(addr, data, cyc);
      cyc = 0;
      budget = -6 - clock;
      hi_lim = status.iplrom_enable ? 0xffc0u : 0x10000u;
      pc_lim = hi_lim - 0x0100u;
    }
    ram[addr] = data;  //all writes go to RAM, even MMIO writes
  };
  auto rdstack = [&]() __attribute__((always_inline)) -> uint8 {
    cyc++;
    return ram[0x0100 | ++regs.sp];
  };
  auto wrstack = [&](uint8 data) __attribute__((always_inline)) {
    cyc++;
    ram[0x0100 | regs.sp--] = data;
  };
  struct Io {
    unsigned &cyc;
    alwaysinline void operator()() { cyc++; }
    alwaysinline void operator()(unsigned clocks) { cyc += clocks; }
  } io = { cyc };

  uint16 l_rd = rd, l_wr = wr, l_dp = dp, l_bit = bit;

  #define op_readpc() rd_pc()
  #define op_readdp(addr) rd_dp((regs.p.p << 8) + ((addr) & 0xff))
  #define op_writedp(addr, data) wr8((regs.p.p << 8) + ((addr) & 0xff), data)
  #define op_readaddr(addr) rd8(addr)
  #define op_writeaddr(addr, data) wr8(addr, data)
  #define op_readstack() rdstack()
  #define op_writestack(data) wrstack(data)
  #define op_io io
  #define ee_idle_check(d) do { ee_idle_check_tick((d), cyc); cyc = 0; budget = -6 - clock; } while(0)
  #define rd l_rd
  #define wr l_wr
  #define dp l_dp
  #define bit l_bit

  #undef SMP_CYC_BEGIN
  #undef SMP_CYC_CASE
  #undef SMP_CYC_NEXT
  #undef SMP_CYC_END
  #define EE_SMP_FLAT_OPS
  #define SMP_CYC_BEGIN
  #define SMP_CYC_CASE(n)
  #define SMP_CYC_NEXT
  #define SMP_CYC_END

  do {
    uint8 op = op_readpc();

    switch(op) {
      #include "core/oppseudo_misc.cpp"
      #include "core/oppseudo_mov.cpp"
      #include "core/oppseudo_pc.cpp"
      #include "core/oppseudo_read.cpp"
      #include "core/oppseudo_rmw.cpp"
      default: __builtin_unreachable();
    }
  } while((int)cyc < budget);

  #undef EE_SMP_FLAT_OPS
  #undef rd
  #undef wr
  #undef dp
  #undef bit
  #undef op_readpc
  #undef op_readdp
  #undef op_writedp
  #undef op_readaddr
  #undef op_writeaddr
  #undef op_readstack
  #undef op_writestack
  #undef op_io
  #undef ee_idle_check

  rd = l_rd; wr = l_wr; dp = l_dp; bit = l_bit;
  opcode_number = 0;
  tick(cyc);
  while(clock < 0) op_step();
}
#endif
