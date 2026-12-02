// bptctl FILE COMMAND ...   a small command-line front end for the tree.
//
//   put KEY VALUE | get KEY | del KEY | scan [LO [HI]] | load  (TAB-separated lines on stdin)
//   stats | check
#include <iostream>
#include <string>

#include "bpt/btree.hpp"

static int usage() {
    std::cerr << "usage: bptctl FILE put KEY VALUE | get KEY | del KEY | scan [LO [HI]] | load | stats | check\n";
    return 2;
}

int main(int argc, char** argv) {
    if (argc < 3) return usage();
    std::string cmd = argv[2];
    try {
        bpt::BTree t(argv[1]);
        if (cmd == "put" && argc == 5) {
            t.put(argv[3], argv[4]);
        } else if (cmd == "get" && argc == 4) {
            auto v = t.get(argv[3]);
            if (!v) {
                std::cerr << "not found\n";
                return 1;
            }
            std::cout << *v << "\n";
        } else if (cmd == "del" && argc == 4) {
            if (!t.erase(argv[3])) {
                std::cerr << "not found\n";
                return 1;
            }
        } else if (cmd == "scan" && argc <= 5) {
            t.scan(argc > 3 ? argv[3] : "", argc > 4 ? argv[4] : "", [](std::string_view k, std::string_view v) {
                std::cout << k << "\t" << v << "\n";
                return true;
            });
        } else if (cmd == "load" && argc == 3) {
            std::string line;
            std::size_t n = 0;
            while (std::getline(std::cin, line)) {
                auto tab = line.find('\t');
                if (tab == std::string::npos) continue;
                t.put(line.substr(0, tab), line.substr(tab + 1));
                n++;
            }
            std::cout << "loaded " << n << " pairs\n";
        } else if ((cmd == "stats" || cmd == "check") && argc == 3) {
            auto s = t.check();
            std::cout << "keys " << s.keys << "\nheight " << s.height << "\npages " << s.pages << " (" << s.leaves
                      << " leaves, " << s.internals << " internal, " << s.free_pages << " free)\nleaf fill "
                      << s.leaf_fill * 100 << "%\ninternal fill " << s.internal_fill * 100 << "%\n";
            if (cmd == "check") std::cout << "all invariants hold\n";
        } else {
            return usage();
        }
        t.flush();
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
