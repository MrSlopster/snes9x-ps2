#ifndef SMP_CYC_BEGIN
  #define SMP_CYC_BEGIN   switch(++opcode_cycle) {
  #define SMP_CYC_CASE(n) case n:
  #define SMP_CYC_NEXT    break;
  #define SMP_CYC_END     opcode_cycle = 0; break; }
#endif

case 0x7d: {
  op_io();
  regs.B.a = regs.x;
  regs.p.n = !!(regs.B.a & 0x80);
  regs.p.z = (regs.B.a == 0);
  break;
}

case 0xdd: {
  op_io();
  regs.B.a = regs.B.y;
  regs.p.n = !!(regs.B.a & 0x80);
  regs.p.z = (regs.B.a == 0);
  break;
}

case 0x5d: {
  op_io();
  regs.x = regs.B.a;
  regs.p.n = !!(regs.x & 0x80);
  regs.p.z = (regs.x == 0);
  break;
}

case 0xfd: {
  op_io();
  regs.B.y = regs.B.a;
  regs.p.n = !!(regs.B.y & 0x80);
  regs.p.z = (regs.B.y == 0);
  break;
}

case 0x9d: {
  op_io();
  regs.x = regs.sp;
  regs.p.n = !!(regs.x & 0x80);
  regs.p.z = (regs.x == 0);
  break;
}

case 0xbd: {
  op_io();
  regs.sp = regs.x;
  break;
}

case 0xe8: {
  regs.B.a = op_readpc();
  regs.p.n = !!(regs.B.a & 0x80);
  regs.p.z = (regs.B.a == 0);
  break;
}

case 0xcd: {
  regs.x = op_readpc();
  regs.p.n = !!(regs.x & 0x80);
  regs.p.z = (regs.x == 0);
  break;
}

case 0x8d: {
  regs.B.y = op_readpc();
  regs.p.n = !!(regs.B.y & 0x80);
  regs.p.z = (regs.B.y == 0);
  break;
}

case 0xe6: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.a = op_readdp(regs.x);
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xbf: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.a = op_readdp(regs.x++);
    op_io();
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xe4: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.a = op_readdp(sp);
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xf8: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.x = op_readdp(sp);
    regs.p.n = !!(regs.x & 0x80);
    regs.p.z = (regs.x == 0);
    SMP_CYC_END
  break;
}

case 0xeb: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.y = op_readdp(sp);
    regs.p.n = !!(regs.B.y & 0x80);
    regs.p.z = (regs.B.y == 0);
    SMP_CYC_END
  break;
}

case 0xf4: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp = op_readpc();
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.a = op_readdp(sp + regs.x);
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xf9: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp = op_readpc();
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.x = op_readdp(sp + regs.B.y);
    regs.p.n = !!(regs.x & 0x80);
    regs.p.z = (regs.x == 0);
    SMP_CYC_END
  break;
}

case 0xfb: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp = op_readpc();
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.y = op_readdp(sp + regs.x);
    regs.p.n = !!(regs.B.y & 0x80);
    regs.p.z = (regs.B.y == 0);
    SMP_CYC_END
  break;
}

case 0xe5: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp  = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    sp |= op_readpc() << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    regs.B.a = op_readaddr(sp);
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xe9: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp  = op_readpc();
    sp |= op_readpc() << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.x = op_readaddr(sp);
    regs.p.n = !!(regs.x & 0x80);
    regs.p.z = (regs.x == 0);
    SMP_CYC_END
  break;
}

case 0xec: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp  = op_readpc();
    sp |= op_readpc() << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.y = op_readaddr(sp);
    regs.p.n = !!(regs.B.y & 0x80);
    regs.p.z = (regs.B.y == 0);
    SMP_CYC_END
  break;
}

case 0xf5: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp  = op_readpc();
    sp |= op_readpc() << 8;
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.a = op_readaddr(sp + regs.x);
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xf6: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp  = op_readpc();
    sp |= op_readpc() << 8;
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.a = op_readaddr(sp + regs.B.y);
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xe7: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp = op_readpc() + regs.x;
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    sp  = op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    sp |= op_readdp(dp + 1) << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    regs.B.a = op_readaddr(sp);
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xf7: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp = op_readpc();
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    sp  = op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    sp |= op_readdp(dp + 1) << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    regs.B.a = op_readaddr(sp + regs.B.y);
    regs.p.n = !!(regs.B.a & 0x80);
    regs.p.z = (regs.B.a == 0);
    SMP_CYC_END
  break;
}

case 0xfa: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    rd = op_readdp(sp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    dp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    op_writedp(dp, rd);
    SMP_CYC_END
  break;
}

case 0x8f: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    rd = op_readpc();
    dp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(dp, rd);
    SMP_CYC_END
  break;
}

case 0xc6: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(regs.x);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(regs.x, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xaf: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    op_io(2);
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_writedp(regs.x++, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xc4: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(dp, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xd8: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(dp, regs.x);
    SMP_CYC_END
  break;
}

case 0xcb: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(dp, regs.B.y);
    SMP_CYC_END
  break;
}

case 0xd4: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    op_io();
    dp += regs.x;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(dp, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xd9: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    op_io();
    dp += regs.B.y;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(dp, regs.x);
    SMP_CYC_END
  break;
}

case 0xdb: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    op_io();
    dp += regs.x;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(dp, regs.B.y);
    SMP_CYC_END
  break;
}

case 0xc5: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    dp |= op_readpc() << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_readaddr(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    op_writeaddr(dp, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xc9: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    dp |= op_readpc() << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_readaddr(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    op_writeaddr(dp, regs.x);
    SMP_CYC_END
  break;
}

case 0xcc: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    dp |= op_readpc() << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_readaddr(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    op_writeaddr(dp, regs.B.y);
    SMP_CYC_END
  break;
}

case 0xd5: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    dp |= op_readpc() << 8;
    op_io();
    dp += regs.x;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readaddr(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writeaddr(dp, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xd6: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    dp |= op_readpc() << 8;
    op_io();
    dp += regs.B.y;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readaddr(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writeaddr(dp, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xc7: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp  = op_readpc();
    op_io();
    sp += regs.x;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    dp  = op_readdp(sp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    dp |= op_readdp(sp + 1) << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    op_readaddr(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(5)
    op_writeaddr(dp, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xd7: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp  = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    dp  = op_readdp(sp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    dp |= op_readdp(sp + 1) << 8;
    op_io();
    dp += regs.B.y;
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    op_readaddr(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(5)
    op_writeaddr(dp, regs.B.a);
    SMP_CYC_END
  break;
}

case 0xba: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    regs.B.a = op_readdp(sp);
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    regs.B.y = op_readdp(sp + 1);
    regs.p.n = !!(regs.ya & 0x8000);
    regs.p.z = (regs.ya == 0);
    SMP_CYC_END
  break;
}

case 0xda: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp = op_readpc();
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    op_readdp(dp);
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writedp(dp,     regs.B.a);
    SMP_CYC_NEXT
  SMP_CYC_CASE(4)
    op_writedp(dp + 1, regs.B.y);
    SMP_CYC_END
  break;
}

case 0xaa: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    sp  = op_readpc();
    sp |= op_readpc() << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    bit = sp >> 13;
    sp &= 0x1fff;
    rd = op_readaddr(sp);
    regs.p.c = !!(rd & (1 << bit));
    SMP_CYC_END
  break;
}

case 0xca: {
  SMP_CYC_BEGIN
  SMP_CYC_CASE(1)
    dp  = op_readpc();
    dp |= op_readpc() << 8;
    SMP_CYC_NEXT
  SMP_CYC_CASE(2)
    bit = dp >> 13;
    dp &= 0x1fff;
    rd = op_readaddr(dp);
    if(regs.p.c)rd |=  (1 << bit);
    else        rd &= ~(1 << bit);
    op_io();
    SMP_CYC_NEXT
  SMP_CYC_CASE(3)
    op_writeaddr(dp, rd);
    SMP_CYC_END
  break;
}

