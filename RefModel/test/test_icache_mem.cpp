// test_icache_mem.cpp -- ICacheMem 基础测试（R1 整行读 / W2 / CLR）
#include "ICacheMem.hpp"
#include <cassert>
#include <iostream>

using namespace icache;

static Line makeLine(Word base) {
    Line l{};
    for (int i = 0; i < WORDS_PER_BLOCK; ++i) l[i] = base + static_cast<Word>(i);
    return l;
}

int main() {
    std::cout << "=== ICacheMem test ===\n";

    ICacheMem mem;
    for (int s = 0; s < NUM_SETS; ++s)
        for (int w = 0; w < NUM_WAYS; ++w) {
            assert(!mem.getValid(s, w));
            assert(mem.getTag(s, w) == 0);
            for (int o = 0; o < WORDS_PER_BLOCK; ++o) assert(mem.getWord(s, w, o) == 0);
        }

    // W2: fill full line into set 5, way 2
    const Line line = makeLine(0x1000);
    mem.w2_req = ICacheMem::W2Req{ true, 5, 2, 0x12345, line };
    mem.tick();
    mem.w2_req = ICacheMem::W2Req{};
    assert(mem.getValid(5, 2));
    assert(mem.getTag(5, 2) == 0x12345);
    assert(mem.getLine(5, 2) == line);
    for (int o = 0; o < WORDS_PER_BLOCK; ++o)
        assert(mem.getWord(5, 2, o) == line[o]);

    // R1: next tick returns all ways' tag/valid and full line for target way
    mem.r1_req = ICacheMem::R1Req{ true, 5 };
    mem.tick();
    mem.r1_req = ICacheMem::R1Req{};
    assert(mem.r1_resp.valid[2]);
    assert(!mem.r1_resp.valid[0] && !mem.r1_resp.valid[1] && !mem.r1_resp.valid[3]);
    assert(mem.r1_resp.tag[2] == 0x12345);
    assert(mem.r1_resp.line[2] == line);
    for (int o = 0; o < WORDS_PER_BLOCK; ++o)
        assert(mem.r1_resp.line[2][o] == line[o]);

    // CLR only clears valid, keeps tag/data (until next fill overwrites)
    mem.clr_req = ICacheMem::ClearReq{ true, 5, 2 };
    mem.tick();
    mem.clr_req = ICacheMem::ClearReq{};
    assert(!mem.getValid(5, 2));
    assert(mem.getTag(5, 2) == 0x12345);
    assert(mem.getLine(5, 2) == line);

    mem.r1_req = ICacheMem::R1Req{ true, 5 };
    mem.tick();
    mem.r1_req = ICacheMem::R1Req{};
    assert(!mem.r1_resp.valid[2]);
    assert(mem.r1_resp.tag[2] == 0x12345);

    // Refill same way with different line
    const Line line2 = makeLine(0x2000);
    mem.w2_req = ICacheMem::W2Req{ true, 5, 2, 0x22222, line2 };
    mem.tick();
    mem.w2_req = ICacheMem::W2Req{};
    assert(mem.getValid(5, 2));
    assert(mem.getTag(5, 2) == 0x22222);
    assert(mem.getLine(5, 2) == line2);

    // Multiple ways in same set are independent; R1 returns all ways
    const Line line3 = makeLine(0x3000);
    mem.w2_req = ICacheMem::W2Req{ true, 5, 0, 0x33333, line3 };
    mem.tick();
    mem.w2_req = ICacheMem::W2Req{};
    mem.r1_req = ICacheMem::R1Req{ true, 5 };
    mem.tick();
    mem.r1_req = ICacheMem::R1Req{};
    assert(mem.r1_resp.valid[0] && mem.r1_resp.valid[2]);
    assert(!mem.r1_resp.valid[1] && !mem.r1_resp.valid[3]);
    assert(mem.r1_resp.tag[0] == 0x33333 && mem.r1_resp.tag[2] == 0x22222);
    assert(mem.r1_resp.line[0] == line3 && mem.r1_resp.line[2] == line2);

    // readFirst=false/true: same-cycle W2+R1 on same set/way should not corrupt
    // model correctness after fill; explicitly check deterministic sampling.
    ICacheMem memA, memB;
    memA.w2_req = ICacheMem::W2Req{ true, 1, 1, 0xABC, makeLine(0x4000) };
    memB.w2_req = ICacheMem::W2Req{ true, 1, 1, 0xABC, makeLine(0x4000) };
    memB.readFirst = true;
    memA.r1_req = ICacheMem::R1Req{ true, 1 };
    memB.r1_req = ICacheMem::R1Req{ true, 1 };
    memA.tick();
    memB.tick();
    // write-first sees new data; read-first sees initial invalid snapshot
    assert(memA.getValid(1, 1));
    assert(memA.r1_resp.valid[1] && memA.r1_resp.line[1] == makeLine(0x4000));
    assert(memB.getValid(1, 1));
    assert(!memB.r1_resp.valid[1]);

    // Reset clears everything
    mem.reset();
    for (int s = 0; s < NUM_SETS; ++s)
        for (int w = 0; w < NUM_WAYS; ++w)
            assert(!mem.getValid(s, w));

    std::cout << "=== all ICacheMem tests passed ===\n";
    return 0;
}
