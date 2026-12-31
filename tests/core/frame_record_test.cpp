// Unit tests of the per-frame record's file (player/frame_record.h): rows reach the file in flushed
// chunks while the run goes, so a crash loses at most one chunk; the row limit is reported as a
// truncation, not passed over silently; a write error stops the record and is reported; a file that
// can't be created is reported. Writes under the build folder (ctest's working directory).
#include <atomic>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "player/frame_record.h"
#include "test_runner.h"

using radical::player::FrameRecord;

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

std::vector<std::string> lines_of(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<std::string> out;
    for (std::string l; std::getline(f, l);) out.push_back(l);
    return out;
}

}  // namespace

RADICAL_TEST_MAIN() {
    const std::vector<std::string> cols = {"frame", "work_ms", "count"};
    const std::string path = "frame_record_test.tsv";
    {
        FrameRecord r;
        FrameRecord::Options o;
        o.chunk_rows = 100;
        o.max_rows = 1000;
        expect(r.open(path, cols, o), "the record opens");
        // The header is in the file before any row.
        std::vector<std::string> l = lines_of(path);
        expect(l.size() == 1 && l[0] == "frame\twork_ms\tcount", "the header is written at once");
        for (int i = 0; i < 250; i++) {
            const float row[] = {float(i), 16.25f, 3};
            if (r.add(row, 3) != FrameRecord::Add::Ok) expect(false, "row " + std::to_string(i) + " is taken");
        }
        // Two whole chunks are in the file while the run goes; the third is buffered. A crash now
        // would lose at most those 50 rows.
        l = lines_of(path);
        expect(l.size() == 1 + 200 && r.rows_written() == 200, "two chunks of 100 rows are in the file before the end (" +
                                                                    std::to_string(l.size() - 1) + " rows)");
        expect(l.size() > 1 && l[1] == "0\t16.25\t3", "a row: counts as integers, times with two decimals: " + (l.size() > 1 ? l[1] : ""));
        expect(r.close() && !r.failed() && !r.truncated(), "the record closes cleanly");
        l = lines_of(path);
        expect(l.size() == 1 + 250 && l.back() == "249\t16.25\t3", "every row is in the file at the end");
    }
    {
        // The row limit is a truncation, reported once, with the rows past it counted.
        FrameRecord r;
        FrameRecord::Options o;
        o.chunk_rows = 7;
        o.max_rows = 20;
        r.open(path, cols, o);
        int truncated = 0, off = 0;
        for (int i = 0; i < 30; i++) {
            const float row[] = {float(i), 1, 1};
            FrameRecord::Add a = r.add(row, 3);
            truncated += a == FrameRecord::Add::Truncated;
            off += a == FrameRecord::Add::Off;
        }
        expect(truncated == 1 && off == 9 && r.truncated() && r.rows_dropped() == 10,
               "the limit: one Truncated, then Off, 10 rows dropped (" + std::to_string(r.rows_dropped()) + ")");
        expect(r.rows_written() == 20, "the 20 rows before the limit are written at once, not left buffered");
        r.close();
        expect(lines_of(path).size() == 1 + 20, "the file holds the header and 20 rows");
    }
    {
        // A write error: reported, and the record stops (the rows of that chunk and after are lost).
        int writes = 0;
        std::ostringstream got;
        FrameRecord::Sink sink = [&](const char* d, size_t n) {
            if (++writes == 3) return false;  // the header, the first chunk, then a failure
            got.write(d, std::streamsize(n));
            return true;
        };
        FrameRecord r;
        FrameRecord::Options o;
        o.chunk_rows = 5;
        expect(r.open("(sink)", cols, o, sink), "a record on a sink opens");
        int failed = 0, off = 0;
        for (int i = 0; i < 20; i++) {
            const float row[] = {float(i), 2, 2};
            FrameRecord::Add a = r.add(row, 3);
            failed += a == FrameRecord::Add::Failed;
            off += a == FrameRecord::Add::Off;
        }
        expect(failed == 1 && off == 10 && r.failed() && !r.error().empty(),
               "a failed write is reported once (" + r.error() + "), then the record is off");
        expect(r.rows_written() == 5 && r.rows_dropped() == 15, "5 rows written, 15 lost (" + std::to_string(r.rows_dropped()) + ")");
        expect(!r.close(), "close reports the failure");
    }
    {
        // A file that can't be created.
        FrameRecord r;
        expect(!r.open("no-such-folder-xyz/frames.tsv", cols, FrameRecord::Options()) && r.failed() && !r.error().empty(),
               "a file that can't be created is reported: " + r.error());
        const float row[] = {0, 0, 0};
        expect(r.add(row, 3) == FrameRecord::Add::Off, "... and nothing is recorded");
    }
    {
        // Async mode writes every row on the background thread and drains cleanly on close().
        FrameRecord r;
        FrameRecord::Options o;
        o.chunk_rows = 40;
        o.max_rows = 1000;
        o.async = true;
        expect(r.open(path, cols, o), "async record opens");
        for (int i = 0; i < 150; i++) {
            const float row[] = {float(i), 8.5f, 2};
            if (r.add(row, 3) != FrameRecord::Add::Ok) expect(false, "async row " + std::to_string(i) + " is taken");
        }
        expect(r.close() && !r.failed() && !r.truncated(), "async record closes cleanly");
        std::vector<std::string> l = lines_of(path);
        expect(l.size() == 1 + 150 && r.rows_written() == 150 && l.back() == "149\t8.50\t2",
               "async record wrote all 150 rows (" + std::to_string(l.size() - 1) + ")");
    }
    {
        // Async mode surfaces a writer failure and accounts for written/dropped rows on close().
        int writes = 0;
        FrameRecord::Sink sink = [&](const char*, size_t) {
            return ++writes < 3;  // header + 1st chunk succeed; 2nd chunk fails
        };
        FrameRecord r;
        FrameRecord::Options o;
        o.chunk_rows = 5;
        o.async = true;
        expect(r.open("(async-sink)", cols, o, sink), "async sink record opens");
        for (int i = 0; i < 15; i++) {
            const float row[] = {float(i), 1.0f, 1};
            r.add(row, 3);
        }
        expect(!r.close() && r.failed() && r.rows_written() == 5 && r.rows_dropped() == 10,
               "async sink failure reported on close: written=" + std::to_string(r.rows_written()) +
                   " dropped=" + std::to_string(r.rows_dropped()));
    }
    {
        // Explicit flush(true) drains partial chunks (< chunk_rows) to disk immediately in async
        // mode and stays thread-safe with concurrent add() calls (e.g. Vita power-suspend flush).
        FrameRecord r;
        FrameRecord::Options o;
        o.chunk_rows = 600;
        o.max_rows = 10000;
        o.async = true;
        expect(r.open(path, cols, o), "async flush record opens");
        for (int i = 0; i < 37; i++) {
            const float row[] = {float(i), 16.5f, 1};
            expect(r.add(row, 3) == FrameRecord::Add::Ok, "pre-flush row accepted");
        }
        // Before flush, fewer than chunk_rows have been added so file still only has the header.
        expect(lines_of(path).size() == 1, "partial chunk stays buffered before flush");
        expect(r.flush(true), "flush(true) succeeds on partial async chunk");
        std::vector<std::string> l = lines_of(path);
        expect(l.size() == 1 + 37 && l.back() == "36\t16.50\t1",
               "flush(true) wrote all 37 buffered rows to disk (" + std::to_string(l.size() - 1) + ")");

        // Concurrent flush(true) from another thread while add() appends more rows.
        std::atomic<bool> done{false};
        std::thread flusher([&] {
            while (!done.load(std::memory_order_acquire)) r.flush(true);
            r.flush(true);
        });
        for (int i = 37; i < 200; i++) {
            const float row[] = {float(i), 33.25f, 2};
            r.add(row, 3);
        }
        done.store(true, std::memory_order_release);
        flusher.join();
        expect(r.close() && !r.failed() && !r.truncated(), "concurrent flush record closes cleanly");
        l = lines_of(path);
        expect(l.size() == 1 + 200 && r.rows_written() == 200 && l.back() == "199\t33.25\t2",
               "all 200 rows present after concurrent flushes (" + std::to_string(l.size() - 1) + ")");
    }
    std::remove(path.c_str());
    std::printf("frame record: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
