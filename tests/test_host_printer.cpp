// SPDX-License-Identifier: GPL-3.0-or-later
// The printer on the parallel port: bytes in, pages out (src/app/host_printer.*).
#include "app/host_printer.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace em34xx;
namespace fs = std::filesystem;

namespace {
struct Pages : PageSink {
    std::vector<pcl::Page> pages;
    void page(pcl::Page&& p) override { pages.push_back(std::move(p)); }
};

void send(HostPrinter& p, const std::string& bytes) {
    for (char c : bytes) p.strobe(uint8_t(c));
}

bool inked(const pcl::Page& page) {
    for (uint8_t v : page.pixels)
        if (v < 128) return true;
    return false;
}
} // namespace

TEST_CASE("host printer: on line and ready; a form feed prints a page") {
    Pages sink;
    HostPrinter p(&sink);
    const ParallelStatus s = p.status();
    CHECK_FALSE(s.busy);
    CHECK_FALSE(s.error);
    CHECK(s.selected);
    CHECK_FALSE(s.paper_end);

    send(p, "HELLO\r\n");
    CHECK(sink.pages.empty());
    send(p, "\f");
    REQUIRE(sink.pages.size() == 1);
    CHECK(sink.pages[0].dpi == 300);
    CHECK(inked(sink.pages[0]));
}

TEST_CASE("host printer: out of paper, off line or in error, it says so on the status lines") {
    em34xx::HostPrinter printer(nullptr);
    using C = em34xx::PrinterCondition;
    CHECK(printer.condition() == C::Ready);
    REQUIRE(printer.set_condition(C::PaperOut));
    em34xx::ParallelStatus s = printer.status();
    CHECK(s.paper_end);
    CHECK(s.busy);
    CHECK(s.error);
    CHECK_FALSE(s.selected);
    REQUIRE(printer.set_condition(C::Offline));
    s = printer.status();
    CHECK_FALSE(s.paper_end);
    CHECK(s.busy);
    CHECK(s.error);
    CHECK_FALSE(s.selected);
    REQUIRE(printer.set_condition(C::Error));
    s = printer.status();
    CHECK(s.busy);
    CHECK(s.error);
    CHECK(s.selected);
    REQUIRE(printer.set_condition(C::Ready));
    s = printer.status();
    CHECK_FALSE(s.busy);
    CHECK_FALSE(s.error);
    CHECK(s.selected);
    CHECK_FALSE(s.paper_end);
}

TEST_CASE("host printer: a page still in the printer comes out when it goes") {
    Pages sink;
    {
        HostPrinter p(&sink);
        send(p, "\x1b" "E" "TEXT");
    }
    CHECK(sink.pages.size() == 1);
}

TEST_CASE("host printer: the raw bytes go to the capture file too") {
    const fs::path dir = fs::temp_directory_path() / "em34xx_test_host_printer";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string cap = (dir / "raw.bin").string();
    {
        HostPrinter p(nullptr);
        std::string error;
        REQUIRE(p.capture_to(cap, error));
        send(p, "AB\f");
    }
    std::string raw;
    {   // closed before the directory goes: Windows will not remove an open file
        std::ifstream in(cap, std::ios::binary);
        raw.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    CHECK(raw == "AB\f");
    fs::remove_all(dir);
}

TEST_CASE("page folder: numbered bitmaps, continuing after the pages already there") {
    const fs::path dir = fs::temp_directory_path() / "em34xx_test_page_folder";
    fs::remove_all(dir);
    fs::create_directories(dir);
    std::ofstream(dir / "page-0007.bmp") << "old";
    {
        PageFolder folder;
        std::string error;
        REQUIRE(folder.open(dir.string(), error));
        HostPrinter p(&folder);
        send(p, "ONE\fTWO\f");
    }
    CHECK(fs::exists(dir / "page-0008.bmp"));
    CHECK(fs::exists(dir / "page-0009.bmp"));
    CHECK(fs::file_size(dir / "page-0008.bmp") > 1000);
    fs::remove_all(dir);
}
