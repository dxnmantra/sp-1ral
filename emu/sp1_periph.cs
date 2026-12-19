// SPDX-License-Identifier: Apache-2.0
// Minimal register-level nRF52840 models for the SP-1 emulator (Renode 1.17, `include @this.cs`).
// Not cycle accurate: events are scheduled on Renode virtual time with fixed delays.
//   Sp1ClockPower  CLOCK + POWER at 0x40000000 (clock start events, RESETREAS, GPREGRET/2 kept
//                  across reset, SYSTEMOFF logged). Replaces Renode's NRF_CLOCK.
//   Sp1Wdt         WDT at 0x40010000 (CRV/RREN/RR/RUNSTATUS/REQSTATUS, keeps running over a soft
//                  reset, resets the machine with RESETREAS.DOG). Replaces Renode's NRF52840_Watchdog.
//   Sp1Pwm         PWM0-3 (SEQSTART/STOP, SEQSTARTED/SEQEND/LOOPSDONE/STOPPED, SHORTS, INTEN).
//   Sp1Saadc       SAADC (START/SAMPLE/STOP/CALIBRATEOFFSET, EasyDMA RESULT, per-AIN mV knobs).
//   Sp1I2s         I2S TX in target mode (TXPTRUPD per block at 48 kHz, STOPPED). Replaces
//                  Renode's NRF52840_I2S.
using System;
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public abstract class Sp1Base : IDoubleWordPeripheral, IKnownSize
    {
        protected Sp1Base(IMachine machine)
        {
            this.machine = machine;
            IRQ = new GPIO();
        }

        public GPIO IRQ { get; }
        public long Size => 0x1000;
        public virtual void Reset() { }

        public abstract uint ReadDoubleWord(long offset);
        public abstract void WriteDoubleWord(long offset, uint value);

        protected void After(double us, Action a)
        {
            machine.ScheduleAction(TimeInterval.FromMicroseconds((ulong)Math.Max(1, us)), _ => a());
        }

        protected uint Reg(long off) { uint v; return regs.TryGetValue(off, out v) ? v : 0; }

        // Virtual time in seconds, for log lines the gate parses ("vt=12.345").
        protected string Vt() { return "vt=" + machine.LocalTimeSource.ElapsedVirtualTime.TotalSeconds.ToString("F3"); }

        protected readonly IMachine machine;
        protected readonly Dictionary<long, uint> regs = new Dictionary<long, uint>();
    }

    // Events at 0x100 + 4*i, interrupt bit i (nRF52 convention for CLOCK/POWER, PWM, SAADC).
    public abstract class Sp1EvBase : Sp1Base
    {
        protected Sp1EvBase(IMachine machine) : base(machine) { }

        protected void Fire(int i) { events |= 1u << i; Update(); }
        protected void Update() { IRQ.Set((events & inten) != 0); }

        // Returns true if handled.
        protected bool EvRead(long off, out uint v)
        {
            v = 0;
            if (off >= 0x100 && off < 0x180) { v = (events >> (int)((off - 0x100) / 4)) & 1; return true; }
            if (off == 0x300 || off == 0x304 || off == 0x308) { v = inten; return true; }
            return false;
        }

        protected bool EvWrite(long off, uint v)
        {
            if (off >= 0x100 && off < 0x180)
            {
                int i = (int)((off - 0x100) / 4);
                if (v == 0) events &= ~(1u << i); else events |= 1u << i;
                Update(); return true;
            }
            if (off == 0x300) { inten = v; Update(); return true; }
            if (off == 0x304) { inten |= v; Update(); return true; }
            if (off == 0x308) { inten &= ~v; Update(); return true; }
            return false;
        }

        public override void Reset() { events = 0; inten = 0; IRQ.Unset(); }

        protected uint events, inten;
    }

    public class Sp1ClockPower : Sp1EvBase
    {
        public const uint OFF = 1u << 16, DOG = 1u << 1, SREQ = 1u << 2;
        // Set by Sp1Wdt right before it resets the machine; otherwise a reset is a soft reset.
        public static uint NextReason = SREQ;

        public Sp1ClockPower(IMachine machine) : base(machine) { resetreas = OFF; }

        public uint ResetReas { get { return resetreas; } set { resetreas = value; } }
        public uint Gpregret2 { get { return gpregret2; } set { gpregret2 = value; } }
        public bool Vbus { get; set; }
        public int SystemOffCount { get; private set; }

        public override void Reset()
        {
            base.Reset();
            hfRunning = lfRunning = false;
            resetreas |= NextReason;      // RESETREAS accumulates until cleared
            this.Log(LogLevel.Warning, "SP1 reset: RESETREAS=0x{0:X8} GPREGRET2=0x{1:X2} {2}", resetreas, gpregret2, Vt());
            NextReason = SREQ;
            // GPREGRET/GPREGRET2 are retained over a reset (nRF52840 PS, POWER).
        }

        public override uint ReadDoubleWord(long off)
        {
            uint v;
            if (EvRead(off, out v)) return v;
            switch (off)
            {
                case 0x408: return hfRunning ? 1u : 0u;                                  // HFCLKRUN
                case 0x40C: return hfRunning ? (1u << 16) | 1u : 0u;                     // HFCLKSTAT xtal running
                case 0x414: return lfRunning ? 1u : 0u;                                  // LFCLKRUN
                case 0x418: return lfRunning ? (1u << 16) | (Reg(0x518) & 3) : 0u;       // LFCLKSTAT
                case 0x41C: return Reg(0x518) & 3;                                        // LFCLKSRCCOPY
                case 0x400: return resetreas;
                case 0x438: return Vbus ? 3u : 0u;                                       // USBREGSTATUS
                case 0x51C: return gpregret;
                case 0x520: return gpregret2;
                default: return Reg(off);
            }
        }

        public override void WriteDoubleWord(long off, uint v)
        {
            if (EvWrite(off, v)) return;
            switch (off)
            {
                case 0x000: if (v != 0) After(300, () => { hfRunning = true; Fire(0); }); return;  // HFCLKSTART
                case 0x004: if (v != 0) hfRunning = false; return;
                case 0x008: if (v != 0) After(300, () => { lfRunning = true; Fire(1); }); return;  // LFCLKSTART
                case 0x00C: if (v != 0) lfRunning = false; return;
                case 0x010: if (v != 0) After(100, () => Fire(3)); return;                         // CAL -> DONE
                case 0x400: resetreas &= ~v; return;
                case 0x500:
                    if ((v & 1) != 0)
                    {
                        SystemOffCount++;
                        this.Log(LogLevel.Error, "SP1 SYSTEM_OFF entered (count {0}) {1}", SystemOffCount, Vt());
                    }
                    return;
                case 0x51C: gpregret = v & 0xFF; return;
                case 0x520: gpregret2 = v & 0xFF; this.Log(LogLevel.Info, "GPREGRET2 <- 0x{0:X2} {1}", gpregret2, Vt()); return;
                default: regs[off] = v; return;
            }
        }

        bool hfRunning, lfRunning;
        uint resetreas, gpregret, gpregret2;
    }

    public class Sp1Wdt : Sp1EvBase
    {
        public Sp1Wdt(IMachine machine) : base(machine) { }

        public bool Running { get { return running; } }
        public int Timeouts { get; private set; }
        public int Feeds { get; private set; }

        public override void Reset()
        {
            // A soft reset does not stop the WDT; its own reset (and power-on) does.
            if (dogReset || !running)
            {
                base.Reset();
                running = false; dogReset = false; crv = 0xFFFFFFFF; rren = 1; req = 0; gen++;
            }
        }

        public override uint ReadDoubleWord(long off)
        {
            uint v;
            if (EvRead(off, out v)) return v;
            switch (off)
            {
                case 0x400: return running ? 1u : 0u;  // RUNSTATUS
                case 0x404: return req;                // REQSTATUS
                case 0x504: return crv;
                case 0x508: return rren;
                default: return Reg(off);
            }
        }

        public override void WriteDoubleWord(long off, uint v)
        {
            if (EvWrite(off, v)) return;
            if (off == 0x000)
            {
                if (v != 0 && !running)
                {
                    running = true; req = rren;
                    this.Log(LogLevel.Warning, "SP1 WDT started: CRV={0} ({1} ms) RREN=0x{2:X2}", crv, Ms(), rren);
                    Arm();
                }
                return;
            }
            if (off >= 0x600 && off < 0x620)
            {
                int n = (int)((off - 0x600) / 4);
                if (running && v == 0x6E524635 && (rren & (1u << n)) != 0)
                {
                    req &= ~(1u << n);
                    if (req == 0) { req = rren; Feeds++; Arm(); }
                }
                return;
            }
            if (running) return;  // CRV/RREN/CONFIG are locked while running
            switch (off)
            {
                case 0x504: crv = v; return;
                case 0x508: rren = v; return;
                default: regs[off] = v; return;
            }
        }

        double Ms() { return (crv + 1.0) * 1000.0 / 32768.0; }

        void Arm()
        {
            uint g = ++gen;
            After(Ms() * 1000.0, () =>
            {
                if (g != gen || !running) return;
                Timeouts++;
                Fire(0);
                this.Log(LogLevel.Error, "SP1 WDT TIMEOUT -> reset (DOG), timeout #{0} {1}", Timeouts, Vt());
                // ~2 LFCLK cycles later the chip resets (nRF52840 PS, WDT).
                After(61, () =>
                {
                    dogReset = true;
                    Sp1ClockPower.NextReason = Sp1ClockPower.DOG;
                    machine.RequestReset();
                });
            });
        }

        bool running, dogReset;
        uint crv = 0xFFFFFFFF, rren = 1, req, gen;
    }

    public class Sp1Pwm : Sp1EvBase
    {
        // Event indices: STOPPED 1, SEQSTARTED0 2, SEQSTARTED1 3, SEQEND0 4, SEQEND1 5,
        // PWMPERIODEND 6, LOOPSDONE 7 (offset 0x104.. -> index (off-0x100)/4).
        public Sp1Pwm(IMachine machine) : base(machine) { StopOnIdleFiresStopped = true; }

        // Unknown on silicon: whether TASKS_STOP on an idle PWM still gives EVENTS_STOPPED.
        public bool StopOnIdleFiresStopped { get; set; }
        // Fault injection (not silicon behavior): a running PWM stops but never raises STOPPED.
        public bool DropStopped { get; set; }
        public bool Generating { get { return generating; } }
        public string Duty { get { return string.Join(",", duty); } }
        public int Starts { get; private set; }
        public int Stops { get; private set; }

        public override void Reset() { base.Reset(); generating = stopping = false; gen++; regs.Clear(); DropStopped = false; }

        public override uint ReadDoubleWord(long off)
        {
            uint v;
            if (EvRead(off, out v)) return v;
            return Reg(off);
        }

        public override void WriteDoubleWord(long off, uint v)
        {
            if (EvWrite(off, v)) return;
            switch (off)
            {
                case 0x004: if (v != 0) Stop(); return;
                case 0x008: if (v != 0) SeqStart(0); return;
                case 0x00C: if (v != 0) SeqStart(1); return;
                case 0x010: return; // NEXTSTEP
                default: regs[off] = v; return;
            }
        }

        double PeriodUs()
        {
            double clk = 16.0 / (1 << (int)(Reg(0x50C) & 7));        // MHz
            double top = Math.Max(3, Reg(0x508) & 0x7FFF);
            return ((Reg(0x504) & 1) != 0 ? 2 * top : top) / clk;     // MODE UpAndDown doubles
        }

        void SeqStart(int n)
        {
            if ((Reg(0x500) & 1) == 0) return;           // not enabled
            if (stopping) { this.Log(LogLevel.Warning, "SEQSTART[{0}] ignored: STOP pending", n); return; }
            Starts++;
            uint g = ++gen;
            double p = PeriodUs();
            uint cnt = Reg(0x524 + 0x20 * n) & 0x7FFF, refresh = Reg(0x528 + 0x20 * n);
            After(p / 4, () =>
            {
                if (g != gen) return;
                generating = true;
                LoadDuty(n);
                Fire(2 + n);
                After(p * Math.Max(1, cnt) * (refresh + 1), () =>
                {
                    if (g != gen) return;
                    Fire(4 + n);
                    uint shorts = Reg(0x200);
                    if ((shorts & (1u << n)) != 0) { Stop(); return; }   // SEQENDn_STOP
                    if ((Reg(0x514) & 0xFFFF) != 0)                      // LOOP>0: LOOPSDONE
                    {
                        Fire(7);
                        if ((shorts & 0x10) != 0) Stop();                 // LOOPSDONE_STOP
                    }
                    // LOOP=0: keeps generating the last value (nRF52840 PS, PWM).
                });
            });
        }

        void LoadDuty(int n)
        {
            uint ptr = Reg(0x520 + 0x20 * n), cnt = Reg(0x524 + 0x20 * n) & 0x7FFF;
            if (ptr < 0x20000000 || cnt < 4) return;
            var bus = machine.GetSystemBus(this);
            var nd = new uint[4];
            for (int i = 0; i < 4; i++) nd[i] = (uint)(bus.ReadWord(ptr + 2u * (uint)i) & 0x7FFF);
            bool changed = false;
            for (int i = 0; i < 4; i++) if (nd[i] != duty[i]) changed = true;
            if (changed)
            {
                duty = nd;
                this.Log(LogLevel.Info, "LED duty ch0-3 = {0}", string.Join(",", duty));
            }
        }

        void Stop()
        {
            Stops++;
            if (!generating && !stopping)
            {
                if (StopOnIdleFiresStopped) After(1, () => Fire(1));
                return;
            }
            if (stopping) return;
            stopping = true;
            uint g = ++gen;
            After(PeriodUs(), () =>
            {
                generating = false; stopping = false;
                if (DropStopped) { this.Log(LogLevel.Warning, "fault injection: STOPPED event dropped"); return; }
                Fire(1);
            });
        }

        bool generating, stopping;
        uint gen;
        uint[] duty = new uint[4];
    }

    // I2S TX as an I2S target fed by the codec's frame clock: once started (ENABLE set), it
    // takes one TXD buffer per MAXCNT frames at 48 kHz (TXPTRUPD), as if the CS42L42 supplied
    // LRCK. STOP gives STOPPED one block later. Replaces Renode's NRF52840_I2S, which has no
    // target mode. No audio is produced.
    public class Sp1I2s : Sp1EvBase
    {
        // Events: RXPTRUPD 1, STOPPED 2, TXPTRUPD 5 (offset 0x104.. -> index (off-0x100)/4).
        public Sp1I2s(IMachine machine) : base(machine) { }
        public int Blocks { get; private set; }
        // Fault knob: the frame clock stops (a codec that stops clocking LRCK). No TXPTRUPD, and
        // a STOP never sees STOPPED, until it is cleared.
        public bool Stalled { get { return stalled; } set { stalled = value; this.Log(LogLevel.Warning, "Stalled={0} {1}", value, Vt()); } }

        public override void Reset() { base.Reset(); regs.Clear(); gen++; running = false; }

        public override uint ReadDoubleWord(long off)
        {
            uint v;
            if (EvRead(off, out v)) return v;
            return Reg(off);
        }

        public override void WriteDoubleWord(long off, uint v)
        {
            if (EvWrite(off, v)) return;
            switch (off)
            {
                case 0x000: if (v != 0 && (Reg(0x500) & 1) != 0 && !running) { running = true; Tick(++gen, 1); } return;
                case 0x004: if (v != 0 && running) { running = false; uint g = ++gen; Stopped(g); } return;
                case 0x500: regs[off] = v; if ((v & 1) == 0) { running = false; gen++; } return;
                default: regs[off] = v; return;
            }
        }

        double BlockUs() { return Math.Max(1, Reg(0x550) & 0x3FFF) * 1e6 / 48000.0; }

        void Tick(uint g, double us)
        {
            After(us, () =>
            {
                if (g != gen) return;
                if (!stalled) { Blocks++; Fire(5); }
                Tick(g, BlockUs());
            });
        }

        void Stopped(uint g)
        {
            After(BlockUs(), () => { if (g != gen) return; if (stalled) Stopped(g); else Fire(2); });
        }

        bool running, stalled;
        uint gen;
    }

    // USBD: only enough for udc_nrf's enable spin (EVENTCAUSE.READY after ENABLE). No host, no
    // bus traffic: with POWER.USBREGSTATUS = no VBUS the stack never pulls up.
    public class Sp1UsbdStub : Sp1EvBase
    {
        public Sp1UsbdStub(IMachine machine) : base(machine) { }
        public override void Reset() { base.Reset(); regs.Clear(); cause = 0; }

        public override uint ReadDoubleWord(long off)
        {
            uint v;
            if (EvRead(off, out v)) return v;
            return off == 0x400 ? cause : Reg(off);
        }

        public override void WriteDoubleWord(long off, uint v)
        {
            if (EvWrite(off, v)) return;
            if (off == 0x400) { cause &= ~v; return; }
            if (off == 0x500 && (v & 1) != 0) cause |= 1u << 11;  // READY
            regs[off] = v;
        }

        uint cause;
    }

    public class Sp1Saadc : Sp1EvBase
    {
        // Events: STARTED 0, END 1, DONE 2, RESULTDONE 3, CALIBRATEDONE 4, STOPPED 5.
        public Sp1Saadc(IMachine machine) : base(machine) { VddMv = 3300; }

        public int VddMv { get; set; }
        // Timing knob: raise EVENTS_STARTED in the same bus write as TASKS_START (the fastest the
        // silicon could do it) instead of 2 us later. Forces the IRQ into nrfx_saadc_mode_trigger's
        // window between the START write and the saadc_state store.
        public bool StartedImmediate { get; set; }
        // Fault injection (not silicon behavior): conversions never raise END, so the next
        // adc_read() waits forever (the system workqueue stalls in adc-keys).
        public bool DropEnd { get { return dropEnd; } set { dropEnd = value; this.Log(LogLevel.Warning, "DropEnd={0} {1}", value, Vt()); } }
        public int Conversions { get; private set; }

        // Monitor: `adc SetMv 0 1178` = AIN0 at 1178 mV.
        public void SetMv(int ain, int mv) { if (ain >= 0 && ain < 8) mvIn[ain] = mv; }
        public int GetMv(int ain) { return mvIn[ain]; }

        public override void Reset() { base.Reset(); busy = false; started = false; regs.Clear(); amount = 0; StartedImmediate = false; dropEnd = false; }

        public override uint ReadDoubleWord(long off)
        {
            uint v;
            if (EvRead(off, out v)) return v;
            if (off == 0x400) return busy ? 1u : 0u;
            if (off == 0x634) return amount;
            return Reg(off);
        }

        // Debug: last 48 register writes/reads of interest and the model state.
        public string Trace { get { return string.Join(" ", trace) + " | started=" + started + " busy=" + busy +
            " amount=" + amount + "/" + maxcnt + " events=0x" + events.ToString("X") + " inten=0x" + inten.ToString("X") +
            " enable=" + Reg(0x500); } }
        public bool Verbose { get; set; }
        void T(string s) { if (Verbose) this.Log(LogLevel.Error, "SAADC " + s); trace.Enqueue(s); while (trace.Count > 48) trace.Dequeue(); }
        readonly Queue<string> trace = new Queue<string>();

        public override void WriteDoubleWord(long off, uint v)
        {
            if (off < 0x10 || (off >= 0x100 && off < 0x118) || off >= 0x300 && off < 0x30C || off == 0x500)
                T(string.Format("w{0:X}={1:X}", off, v));
            if (EvWrite(off, v)) return;
            switch (off)
            {
                case 0x000:
                    if (v != 0 && (Reg(0x500) & 1) != 0)
                    {
                        ptr = Reg(0x62C); maxcnt = Reg(0x630) & 0x7FFF; amount = 0; started = true;
                        if (StartedImmediate) { T("F0!"); Fire(0); }   // IRQ pending on the very next instruction
                        else After(2, () => { T("F0"); Fire(0); });
                    }
                    return;
                case 0x004: if (v != 0 && started) { busy = true; After(10, Sample); } return;
                case 0x008: if (v != 0) { started = false; busy = false; After(2, () => { T("F5"); Fire(5); }); } return;
                case 0x00C: if (v != 0) After(100, () => { T("F4"); Fire(4); }); return;
                default: regs[off] = v; return;
            }
        }

        void Sample()
        {
            busy = false;
            if (!started) return;
            var bus = machine.GetSystemBus(this);
            int res = new[] { 8, 10, 12, 14 }[Reg(0x5F0) & 3];
            for (int ch = 0; ch < 8 && amount < maxcnt; ch++)
            {
                uint psel = Reg(0x510 + 0x10 * ch) & 0x1F;
                if (psel == 0) continue;
                double mv = psel >= 1 && psel <= 8 ? mvIn[psel - 1] : psel == 9 ? VddMv : 0;
                uint cfg = Reg(0x518 + 0x10 * ch);
                double gain = new[] { 1 / 6.0, 1 / 5.0, 1 / 4.0, 1 / 3.0, 1 / 2.0, 1, 2, 4 }[(cfg >> 8) & 7];
                double vref = ((cfg >> 12) & 1) != 0 ? VddMv / 4.0 : 600.0;
                int raw = (int)Math.Round(mv * gain / vref * (1 << res));
                raw = Math.Max(0, Math.Min((1 << res) - 1, raw));
                bus.WriteWord(ptr + 2u * amount, (ushort)raw);
                amount++;
                Fire(3);
            }
            Conversions++;
            T("SAMPLED" + amount);
            Fire(2);
            if (amount >= maxcnt) { started = false; if (dropEnd) { T("F1 dropped"); return; } T("F1"); Fire(1); }
        }

        bool busy, started, dropEnd;
        uint ptr, maxcnt, amount;
        readonly int[] mvIn = new int[] { 0, 0, 1000, 1000, 3000, 0, 1000, 1000 };
    }
}
