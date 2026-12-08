// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <string>
#include "core/memory/cheat_text_parser.h"

using namespace Core::Memory;
int main() {
    const std::vector<CheatEntry> valid = ParseCheatText("\xEF\xBB\xBF{master}\r\n04000000 00000000 12345678\r\n[one]FFFFFFFF\n[two] 00000000");
    assert(valid.size() == 3 && valid[0].enabled && valid[1].enabled);
    assert(valid[0].definition.opcodes.size() == 3);
    assert(valid[1].definition.opcodes[0] == 0xffffffffu);
    assert(valid[2].cheat_id == 2);
    assert(ParseCheatText("[broken").empty());
    assert(ParseCheatText("{broken").empty());
    assert(ParseCheatText("[] 00000000").empty());
    assert(ParseCheatText("[bad] 0000000").empty());
    assert(ParseCheatText("[bad] 0000000g").empty());
    assert(ParseCheatText("[bad] 000000001").empty());
    assert(ParseCheatText("00000000").empty());
    assert(ParseCheatText("{a}{b}").empty());
    assert(ParseCheatText("[a\nb] 00000000").empty());
    assert(ParseCheatText(std::string("[a]\0", 4)).empty());
    assert(ParseCheatText("[" + std::string(200, 'a') + "] 00000000")[1].definition.readable_name.size() == 200);
    assert(ParseCheatText("[" + std::string(MaxCheatNameBytes + 1, 'a') + "]").empty());
    std::string large = "[large]\n";
    for (std::size_t i = 0; i < MaxCheatOpcodes; ++i) large += "00000000 ";
    assert(ParseCheatText(large)[1].definition.opcodes.size() == MaxCheatOpcodes);
    assert(ParseCheatText(large + "00000000").empty());
    assert(ParseCheatText(std::string(MaxCheatTextBytes + 1, ' ')).empty());
    assert(ParseCheatText("[empty]")[1].enabled == false);
}
