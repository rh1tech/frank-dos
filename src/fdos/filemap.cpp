/*
 * FRANK DOS - reads of an open file straight from the disk image
 *
 * A game with its data in one big file seeks and reads in it hundreds of times
 * a second. Each time the kernel goes over the file's cluster chain, through
 * its buffers, a request to the block driver and INT 13h, sector by sector:
 * 0.7 ms for a few hundred bytes, most of it code that is no longer in the XIP
 * cache. The second read of a file makes a map of where its clusters are in
 * the image, and from then on a read is one of the image file (fdos_21h_fast()).
 *
 * A map is good while fdos_disk_gen stands still: it goes on whenever a buffer
 * is changed (buffer_ref::flag()) and with everything that is written to a
 * disk (INT 13h), and no map is made while a buffer waits to be written. So
 * what the image has is what DOS would have read.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
extern "C" {
#include "bios/bios.h"
#include "hdrs.h"
}
#include "guest_ref.hpp"

extern "C" {
uint32_t fdos_disk_gen;
extern const dos_far_ptr x86_blk_dev;
extern BYTE share_installed;
extern BOOL buffers_unwritten(void);
/* (hle/int13.c) */
bool int13_read_bytes(int disk, uint64_t from, uint32_t to, uint32_t bytes);
}

namespace {
constexpr unsigned MAPS = 4, RUNS = 60;

struct run {
    uint32_t first;     /* the file's cluster */
    uint32_t lba;       /* of its first sector, on the disk */
    uint32_t count;     /* clusters */
};
struct map {
    uint32_t dpb;       /* seg:off, 0: none */
    CLUSTER start;
    uint32_t gen, used;
    uint8_t seen;       /* reads the long way since fdos_disk_gen went on */
    uint8_t disk;       /* 0: C:'s image, 1: D:'s */
    uint8_t shift;      /* bytes per cluster, log2 */
    uint8_t last;       /* the run of the last read */
    uint16_t n;         /* runs; 0: no map (yet) */
    run r[RUNS];
} maps[MAPS];
uint32_t clock_;

inline uint32_t far32(dos_far_ptr p) { return (uint32_t)FP_SEG(p) << 16 | FP_OFF(p); }

map *find(uint32_t dpb, CLUSTER start)
{
    for (map &m : maps)
        if (m.dpb == dpb && m.start == start)
            return &m;
    return nullptr;
}

void make(map &m, dos_far_ptr x86_dpb)
{
    const fdos_guest::dpb_ref d(x86_dpb);
    const dos_far_ptr dev = d.device();
    if (d.dpb_secsize() != 512u || far32(dev) != far32(x86_blk_dev) || buffers_unwritten())
        return;
    const fdos_guest::ddt_ref disk(getddt_far(d.dpb_subunit()));
    const UBYTE drive = disk.driveno();
    if (drive < 0x80 || drive > 0x81)
        return;
    const uint32_t gen = fdos_disk_gen, at = disk.offset();
    const unsigned spc = d.dpb_shftcnt();
    CLUSTER cluster = m.start;
    unsigned n = 0;
    for (uint32_t i = 0; cluster >= 2; ) {
        const uint32_t lba = at + clus2phys(cluster, x86_dpb);
        if (n && m.r[n - 1].lba + (m.r[n - 1].count << spc) == lba)
            m.r[n - 1].count++;
        else if (n == RUNS)
            return;             /* (in too many pieces: the long way) */
        else {
            m.r[n].first = i;
            m.r[n].lba = lba;
            m.r[n++].count = 1;
        }
        if (++i > 0x200000u)
            return;
        CLUSTER done;
        const CLUSTER next = walk_chain(x86_dpb, cluster, 1, &done);
        if (done) {
            cluster = next;
            continue;
        }
        cluster = next_cluster(x86_dpb, cluster);
        if (cluster == LONG_LAST_CLUSTER)
            break;
        if (cluster == 1 || cluster == 0)
            return;
    }
    if (gen != fdos_disk_gen)
        return;
    m.disk = (uint8_t)(drive - 0x80);
    m.shift = (uint8_t)(spc + 9);
    m.last = 0;
    m.n = (uint16_t)n;
}
} // namespace

/* a read of this file, the long way (DosRWSft(), in the kernel) */
extern "C" void file_map_want(dos_far_ptr x86_sft)
{
    const fdos_guest::sft_ref file(x86_sft);
    const CLUSTER start = file.start_cluster();
    const dos_far_ptr dpb = file.dcb();
    if (start < 2 || (file.flags() & (SFT_FDEVICE | SFT_FSHARED)) || far_is_null(dpb))
        return;
    map *m = find(far32(dpb), start);
    if (!m) {
        m = &maps[0];
        for (map &o : maps)
            if (o.used < m->used)
                m = &o;
        m->dpb = far32(dpb);
        m->start = start;
        m->gen = fdos_disk_gen - 1u;
    }
    m->used = ++clock_;
    if (m->gen != fdos_disk_gen) {
        m->gen = fdos_disk_gen;
        m->seen = 0;
        m->n = 0;
    }
    if (m->n || m->seen == 0xFF)
        return;
    if (++m->seen == 3) {
        make(*m, dpb);
        if (m->gen != fdos_disk_gen)
            m->n = 0;
        else if (!m->n && !buffers_unwritten())
            m->seen = 0xFF;     /* (it has none) */
        else if (!m->n)
            m->seen = 0;
    }
}

/* bytes from the file at its position to plain memory. false: the long way */
extern "C" bool file_map_read(dos_far_ptr x86_sft, uint32_t from, uint32_t to, uint32_t bytes, uint32_t *got)
{
    const fdos_guest::sft_ref file(x86_sft);
    map *const m = find(far32(file.dcb()), file.start_cluster());
    if (!m || !m->n || m->gen != fdos_disk_gen || share_installed || !bytes ||
        to + bytes > 0xA0000u || !fdos_vector_is_native(0x13))
        return false;
    const uint32_t size = file.size();
    if (from >= size) {
        *got = 0;
        return true;
    }
    if (bytes > size - from)
        bytes = size - from;
    m->used = ++clock_;
    uint32_t done = 0;
    unsigned i = m->last;
    while (done < bytes) {
        const uint32_t pos = from + done, cl = pos >> m->shift;
        if (cl < m->r[i].first)
            i = 0;
        while (cl - m->r[i].first >= m->r[i].count)
            if (++i >= m->n)
                return false;   /* (its size is past its chain) */
        const run &r = m->r[i];
        const uint32_t in = pos - (r.first << m->shift), left = (r.count << m->shift) - in;
        const uint32_t k = bytes - done < left ? bytes - done : left;
        if (!int13_read_bytes(m->disk, (uint64_t)r.lba * 512u + in, to + done, k))
            return false;
        done += k;
    }
    m->last = (uint8_t)i;
    *got = done;
    return true;
}
