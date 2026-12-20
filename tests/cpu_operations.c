/* Independent architectural vectors, in both timing modes. No ROM needed. */
#include "headless.h"
#include "core/frontend.h"
#define main existing_cpu_timing_main
#include "../benchmarks/cpu_timing.c"
#undef main

#define R(fn) ((1u<<21)|(2u<<16)|(3u<<11)|(fn))
#define S(fn,n) ((2u<<16)|(3u<<11)|((n)<<6)|(fn))
#define I(op,n) (((op)<<26)|(1u<<21)|(3u<<16)|(uint16_t)(n))
struct vector {uint32_t op;uint64_t a,b,result;};
static const struct vector vectors[]={
    {R(0x21),0x7fffffff,1,UINT64_C(0xffffffff80000000)},
    {R(0x23),0,1,UINT64_MAX},{R(0x2d),UINT64_MAX,1,0},
    {R(0x2f),UINT64_C(0x8000000000000000),1,UINT64_C(0x7fffffffffffffff)},
    {R(0x24),UINT64_C(0x123456789abcdef0),UINT64_C(0xff00ff00ff00ff00),UINT64_C(0x120056009a00de00)},
    {R(0x25),UINT64_C(0x123400000000abcd),UINT64_C(0x0000567800000000),UINT64_C(0x123456780000abcd)},
    {R(0x26),UINT64_MAX,0x1234,UINT64_C(0xffffffffffffedcb)},
    {R(0x27),0,0,UINT64_MAX},
    {R(0x2a),UINT64_C(0x8000000000000000),1,1},{R(0x2a),1,UINT64_MAX,0},
    {R(0x2b),UINT64_MAX,1,0},{R(0x2b),0,UINT64_MAX,1},
    {S(0,31),0,1,UINT64_C(0xffffffff80000000)},
    {S(2,31),0,UINT64_C(0xffffffff80000000),1},{S(3,31),0,UINT64_C(0xffffffff80000000),UINT64_MAX},
    {S(0x3c,31),0,1,UINT64_C(0x8000000000000000)},
    {S(0x3e,31),0,UINT64_C(0x8000000000000000),1},
    {S(0x3f,31),0,UINT64_C(0x8000000000000000),UINT64_MAX},
    {R(4),33,1,2},{R(6),33,UINT64_C(0xffffffff80000000),0x40000000},
    {R(7),33,UINT64_C(0xffffffff80000000),UINT64_C(0xffffffffc0000000)},
    {R(0x14),65,1,2},{R(0x16),65,UINT64_C(0x8000000000000000),UINT64_C(0x4000000000000000)},
    {R(0x17),65,UINT64_C(0x8000000000000000),UINT64_C(0xc000000000000000)},
    {I(9,1),0x7fffffff,0,UINT64_C(0xffffffff80000000)},
    {I(0x19,1),UINT64_MAX,0,0},{I(0x19,-1),0,0,UINT64_MAX},
    {I(0xa,-1),UINT64_C(0xfffffffffffffffe),0,1},
    {I(0xb,-1),0,0,1},{I(0xc,0xff00),UINT64_MAX,0,0xff00},
    {I(0xd,0x1234),UINT64_C(0xffffffffffff0000),0,UINT64_C(0xffffffffffff1234)},
    {I(0xe,0xffff),UINT64_MAX,0,UINT64_C(0xffffffffffff0000)},
    {0x3c038000,0,0,UINT64_C(0xffffffff80000000)}
};
static void fresh(unsigned timing)
{
    r4300_jit_destroy(&cpu);memset(&memory,0,sizeof(memory));memset(&mi,0,sizeof(mi));setup(0);
    cpu.cache_timing=timing;cpu.compat_issue_clock=!timing;
    cpu.cp0.regs[CP0_STATUS_REG]=0;cpu.cp0.cycle_count=-100000;
}

static void check_watchpoints(unsigned timing)
{
    for (unsigned store = 0; store < 2; ++store) {
        fresh(timing);
        code[0] = I(store ? 0x2bu : 0x23u, 4);
        code[0x204 / 4] = 0x1234;
        cpu.regs[1] = UINT64_C(0xffffffffa0000200);
        cpu.regs[3] = 0x5678;
        cpu.cp0.regs[CP0_BADVADDR_REG] = 0x12345678;
        cpu.cp0.regs[CP0_WATCHLO_REG] = 0x200 | (store ? 1 : 2);
        r4300_ops_execute_one(&cpu);
        assert((cpu.cp0.regs[CP0_CAUSE_REG] & 0x7c) == CP0_CAUSE_EXCCODE_WATCH);
        assert(cpu.cp0.regs[CP0_EPC_REG] == 0x80000000);
        assert(cpu.cp0.regs[CP0_BADVADDR_REG] == 0x12345678);
        assert(cpu.regs[3] == 0x5678 && code[0x204 / 4] == 0x1234);
        assert(!cpu.write_buffer_count);
    }
    fresh(timing);
    code[0] = I(0x23u, 0);
    code[0x200 / 4] = 0x4321;
    cpu.regs[1] = UINT64_C(0xffffffffa0000200);
    cpu.cp0.regs[CP0_WATCHLO_REG] = 0x202;
    cpu.cp0.regs[CP0_STATUS_REG] = CP0_STATUS_EXL;
    r4300_ops_execute_one(&cpu);
    assert(cpu.watch_pending && cpu.regs[3] == 0x4321);
    cpu.cp0.regs[CP0_STATUS_REG] = 0;
    r4300_ops_execute_one(&cpu);
    assert(!cpu.watch_pending && cpu.cp0.regs[CP0_EPC_REG] == 0x80000004);
    assert((cpu.cp0.regs[CP0_CAUSE_REG] & 0x7c) == CP0_CAUSE_EXCCODE_WATCH);
}

static unsigned check_kuseg_upper_bits(unsigned native, unsigned store)
{
    /* A canonical LUT hit for 0x2200 must not hide a different region or
     * VPN2. An address in region 2 still uses the TLB when KX is clear. */
    static const struct {
        uint32_t upper, entry_hi;
        int miss;
    } probes[] = {
        {0x00000100, 0, 0}, {1, 0, 1}, {1, 1, 0},
        {0x80000000, 0, 1}, {0x80000000, 0x80000000, 0},
        {0xffffffff, 0xc00000ff, 0}
    };
    for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); ++i) {
        setup(native);
        cpu.cache_timing = 1;
        cpu.cp0.regs[CP0_STATUS_REG] = CP0_STATUS_UX;
        cpu.cp0.regs[CP0_CAUSE_REG] = 0;
        cpu.cp0.cycle_count = -100000;
        cpu.instruction_pc.addr = 0x80000040;
        cpu.icache_tags[2] = 1;
        struct tlb_entry* e = &cpu.cp0.tlb.entries[0];
        e->vpn2 = 1;
        e->start_even = 0x2000;
        e->end_even = 0x2fff;
        e->v_even = e->d_even = 1;
        e->c_even = 2;
        cpu.cp0.tlb_entryhi_hi[0] = probes[i].entry_hi;
        if (!probes[i].entry_hi) tlb_map(&cpu.cp0.tlb, 0);
        code[16] = store ? 0xac230000 : 0x8c230000;
        code[0x200 / 4] = 0x1234;
        cpu.regs[1] = ((uint64_t)probes[i].upper << 32) | 0x2200;
        cpu.regs[3] = 0x5678;
        cpu.execute_one(&cpu);
        if (probes[i].miss) {
            assert((cpu.cp0.regs[CP0_CAUSE_REG] & CP0_CAUSE_EXCCODE_MASK) ==
                (store ? CP0_CAUSE_EXCCODE_TLBS : CP0_CAUSE_EXCCODE_TLBL));
            assert(cpu.cp0.regs[CP0_BADVADDR_REG] == 0x2200);
            assert(cpu.cp0.regs_hi[CP0_BADVADDR_REG] == probes[i].upper);
            assert(cpu.cp0.regs[CP0_EPC_REG] == 0x80000040);
            assert(cpu.instruction_pc.addr == 0x80000000 && r4300_cpu_clock(&cpu) == 5);
            assert(cpu.regs[3] == 0x5678 && code[0x200 / 4] == 0x1234);
        } else {
            assert(cpu.instruction_pc.addr == 0x80000044);
            assert(cpu.regs[3] == (store ? 0x5678 : 0x1234));
            assert(code[0x200 / 4] == cpu.regs[3]);
        }
    }
    return sizeof(probes) / sizeof(probes[0]);
}

static void check_tlb_vectors(void)
{
    /* The same noncanonical data address chooses the refill vector by KX,
     * including when a taken branch has to cancel its pending jump. */
    for (unsigned extended = 0; extended < 2; ++extended) {
        fresh(1);
        cpu.cp0.regs[CP0_STATUS_REG] = extended ? CP0_STATUS_KX : 0;
        cpu.regs[1] = INT64_C(0x100002200);
        cpu.instruction_pc.addr = 0x80000040;
        code[16] = 0x10000007; /* BEQ zero, zero, +7 */
        code[17] = 0x8c230000; /* LW r3, 0(r1) */
        cpu.execute_one(&cpu);
        assert(cpu.instruction_pc.addr == (extended ? 0x80000080 : 0x80000000));
        assert(cpu.cp0.regs[CP0_CAUSE_REG] & CP0_CAUSE_BD);
        assert(cpu.cp0.regs[CP0_EPC_REG] == 0x80000040);
    }

    fresh(1);
    cpu.cp0.regs[CP0_STATUS_REG] = CP0_STATUS_BEV | CP0_STATUS_EXL;
    cpu.cp0.regs[CP0_EPC_REG] = 0x80001234;
    cpu.regs[1] = INT64_C(0x100002200);
    code[0] = 0xac230000;
    cpu.execute_one(&cpu);
    assert(cpu.instruction_pc.addr == 0xbfc00380);
    assert(cpu.cp0.regs[CP0_EPC_REG] == 0x80001234);
}

int main(void)
{
    unit_headless();
    /* Reuse architectural checks, not the old flat-clock benchmark profile.
     * Current On/Off clock contracts live in timing.c and the cache suite. */
    check_behavior();unsigned cases=0;
    for(unsigned timing=0;timing<2;++timing){
        check_watchpoints(timing);
        cases += 3;
        fresh(timing);
        cpu.cp0.regs[CP0_STATUS_REG] = CP0_STATUS_CU1 | UINT32_C(0x04000000);
        cpu.cp1.regs[2].float32[0] = -17.0f;
        code[0] = 0x46000024u | (2u << 11) | (4u << 6); /* CVT.W.S */
        r4300_ops_execute_one(&cpu);
        assert(cpu.cp1.regs[4].dword == -17);
        ++cases;

        fresh(timing);
        cpu.cp0.regs[CP0_STATUS_REG] = UINT32_C(0x40000000);
        cpu.regs[1] = UINT64_C(0xffffffffa0000200);
        code[0x200 / 4] = 0x12345678;
        code[0x204 / 4] = 0x87654321;
        code[0] = I(0x37u, 0); /* LD */
        code[1] = 0x48a00000u; /* DMTC2 zero */
        code[2] = 0x48240000u; /* DMFC2 r4 */
        for (unsigned i = 0; i < 3; ++i) r4300_ops_execute_one(&cpu);
        assert(cpu.regs[4] == INT64_C(0x1234567887654321));
        ++cases;
        for(unsigned i=0;i<sizeof(vectors)/sizeof(vectors[0]);++i){
            fresh(timing);code[0]=vectors[i].op;cpu.regs[1]=vectors[i].a;cpu.regs[2]=vectors[i].b;
            r4300_ops_execute_one(&cpu);
            if((uint64_t)cpu.regs[3]!=vectors[i].result)fprintf(stderr,"CPU vector %u timing=%u got=%llx expected=%llx\n",i,timing,(unsigned long long)cpu.regs[3],(unsigned long long)vectors[i].result);
            assert((uint64_t)cpu.regs[3]==vectors[i].result);assert(cpu.regs[0]==0);++cases;
        }
        const unsigned majors[]={4,5,6,7,20,21,22,23};
        for(unsigned k=0;k<8;++k)for(int value=-1;value<=1;++value){
            fresh(timing);unsigned m=majors[k];cpu.regs[1]=value;cpu.regs[2]=0;
            code[0]=(m<<26)|(1<<21)|((m==4||m==5||m==20||m==21)?2<<16:0)|3;
            code[1]=0x24630001;
            int taken=m==4||m==20?value==0:m==5||m==21?value!=0:m==6||m==22?value<=0:value>0;
            r4300_ops_execute_one(&cpu);
            assert(cpu.instruction_pc.addr==(taken?0x80000010:0x80000008));
            assert(cpu.regs[3]==(taken||m<20));++cases;
        }
        /* All conditional link forms test the incoming r31 before
         * installing the link, including when the slot is annulled. */
        for (unsigned rt = 16; rt <= 19; ++rt) for (int value = -1; value <= 1; ++value) {
            fresh(timing);
            cpu.regs[31] = value;
            code[0] = (1u << 26) | (31u << 21) | (rt << 16) | 3;
            code[1] = 0x24630001;
            int taken = (rt & 1) ? value >= 0 : value < 0;
            r4300_ops_execute_one(&cpu);
            assert(cpu.instruction_pc.addr == (taken ? 0x80000010 : 0x80000008));
            assert(cpu.regs[31] == (int64_t)(int32_t)0x80000008);
            assert(cpu.regs[3] == (taken || rt < 18));
            ++cases;
        }
        for(unsigned indirect=0;indirect<2;++indirect){
            fresh(timing);cpu.regs[1]=(int64_t)(int32_t)0x80000040;
            code[0]=indirect?(1<<21)|(5<<11)|9:0x0c000010;code[1]=0x24630001;
            r4300_ops_execute_one(&cpu);assert(cpu.instruction_pc.addr==0x80000040);
            assert(cpu.regs[indirect?5:31]==(int64_t)(int32_t)0x80000008);assert(cpu.regs[3]==1);++cases;
        }
        const struct {unsigned fn;int64_t a,b,hi,lo;} muldiv[]={
            {0x18,-3,7,-1,-21},{0x19,-1,2,1,-2},
            {0x1a,7,3,1,2},{0x1a,-7,3,-1,-2},{0x1b,-2,2,0,0x7fffffff},
            {0x1a,101,INT64_C(0xfffffffd),102,-1431655765},
            {0x1a,101,INT64_C(0x100000003),101,0},
            {0x1c,-3,7,-1,-21},{0x1d,-1,2,1,-2},
            {0x1e,INT64_C(4398046511104),3,1,INT64_C(1466015503701)}
        };
        for(unsigned i=0;i<sizeof(muldiv)/sizeof(muldiv[0]);++i){
            fresh(timing);code[0]=(1<<21)|(2<<16)|muldiv[i].fn;cpu.regs[1]=muldiv[i].a;cpu.regs[2]=muldiv[i].b;
            r4300_ops_execute_one(&cpu);assert(cpu.hi==muldiv[i].hi && cpu.lo==muldiv[i].lo);++cases;
        }
        fresh(timing);code[0]=(1<<21)|(2<<16)|0x21;cpu.regs[1]=7;cpu.regs[2]=8;
        r4300_ops_execute_one(&cpu);assert(cpu.regs[0]==0);++cases;
        fresh(timing);code[0]=R(0x20);cpu.regs[1]=0x7fffffff;cpu.regs[2]=1;cpu.regs[3]=0x55;
        r4300_ops_execute_one(&cpu);assert(cpu.regs[3]==0x55);
        assert((cpu.cp0.regs[CP0_CAUSE_REG]&0x7c)==0x30 && cpu.cp0.regs[CP0_EPC_REG]==0x80000000);++cases;
        fresh(timing);code[0]=0x8c230001;cpu.regs[1]=(int64_t)(int32_t)0x80000000;cpu.regs[3]=0x55;
        r4300_ops_execute_one(&cpu);assert(cpu.regs[3]==0x55);
        assert((cpu.cp0.regs[CP0_CAUSE_REG]&0x7c)==0x10 && cpu.cp0.regs[CP0_BADVADDR_REG]==0x80000001);++cases;
        fresh(timing);code[0]=R(0x2d);cpu.cp0.regs[CP0_STATUS_REG]=CP0_STATUS_MODE_U;
        r4300_ops_execute_one(&cpu);assert((cpu.cp0.regs[CP0_CAUSE_REG]&0x7c)==0x10);++cases;
    }
    for (unsigned cached = 0; cached < 2; ++cached) {
        for (unsigned timing = 0; timing < 2; ++timing) {
            for (unsigned ignore = 0; ignore < 2; ++ignore) {
                setup(cached);
                cpu.cache_timing = timing;
                cpu.compat_issue_clock = !timing;
                cpu.cp0.regs[CP0_STATUS_REG] = 0;
                cpu.cp0.regs[CP0_CAUSE_REG] = 0;
                cpu.cp0.cycle_count = -100000;
                IgnoreTLBExceptions = ignore ? TLB_EXCEPTIONS_IGNORE_ALL : 0;
                code[0] = 0x8c230000; /* LW r3, 0(r1), no TLB entry. */
                cpu.regs[1] = 0x123000;
                cpu.regs[3] = 0x55;
                cpu.execute_one(&cpu);
                assert(cpu.regs[3] == 0x55);
                assert((cpu.cp0.regs[CP0_CAUSE_REG] & 0x7c) == (ignore ? 0 : CP0_CAUSE_EXCCODE_TLBL));
                assert(cpu.instruction_pc.addr == (ignore ? 0x80000004 : 0x80000000));
                if (ignore) {
                    cpu.instruction_pc.addr = 0x123000;
                    cpu.execute_one(&cpu);
                    assert(cpu.instruction_pc.addr == 0x123004);
                    assert(!(cpu.cp0.regs[CP0_STATUS_REG] & CP0_STATUS_EXL));
                }
                ++cases;
            }
        }
    }
    IgnoreTLBExceptions = 0;
    for (unsigned native = 0; native < 2; ++native)
        for (unsigned store = 0; store < 2; ++store)
            cases += check_kuseg_upper_bits(native, store);
    check_tlb_vectors();
    cases += 3;
    r4300_jit_destroy(&cpu);printf("CPU operations: %u independent timing-mode vectors passed.\n",cases);return 0;
}
