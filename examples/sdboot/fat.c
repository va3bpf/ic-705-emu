/*
 * Read-only FAT16/FAT32: find a file in the root directory and load it.
 * The card has an MBR whose first FAT partition holds the file system, as
 * cards are sold and as ic705_emu.py makes them; a card formatted without a
 * partition table (the boot sector at sector 0) works too. Long names are
 * skipped: files are found by their 8.3 name, e.g. BOOT.BIN.
 */
#include "sdboot.h"

static uint8_t sec[512] __attribute__((aligned(4)));
static uint32_t cached;                 /* sector in sec[] when cache_valid */
static int cache_valid;                 /* zero-initialised: also runs from flash (sdhook) */

static struct {
    uint32_t fat_lba;           /* first FAT */
    uint32_t root_lba;          /* FAT16: the fixed root directory */
    uint32_t root_sectors;      /* FAT16: its size; FAT32: 0 */
    uint32_t root_cluster;      /* FAT32: first cluster of the root directory */
    uint32_t data_lba;          /* cluster 2 */
    uint32_t spc;               /* sectors per cluster */
    uint32_t clusters;
    uint32_t fats, fat_size;    /* number of FATs, sectors each */
    uint32_t fsinfo_lba;        /* FAT32: the FSInfo sector, or 0 */
    int fat32;
} v;

static uint32_t le16(const uint8_t *p)
{
    return p[0] | p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | le16(p + 2) << 16;
}

#ifdef FAT_WRITE
static int write_back(void);
#endif

static int read_sector(uint32_t lba)
{
    int r;

    if (cache_valid && lba == cached)
        return 0;
#ifdef FAT_WRITE
    if ((r = write_back())) {
        cache_valid = 0;
        return r;
    }
#endif
    r = sd_read(lba, 1, sec);
    cached = lba;
    cache_valid = !r;
    return r;
}

static int is_boot_sector(const uint8_t *b)
{
    uint32_t spc = b[13];

    return le16(b + 510) == 0xAA55 && le16(b + 11) == 512 && spc && !(spc & (spc - 1)) &&
           le16(b + 14) && (b[16] == 1 || b[16] == 2);
}

int fat_mount(void)
{
    uint32_t part = 0, reserved, fats, entries, total, fat_size;
    int r;

    cache_valid = 0;                    /* a new card may be in the slot */
    if ((r = read_sector(0)))
        return r;
    if (le16(sec + 510) != 0xAA55)
        return E_NOFS;
    if (!is_boot_sector(sec)) {         /* an MBR: take the first FAT partition */
        for (int i = 0; i < 4 && !part; i++) {
            const uint8_t *e = sec + 446 + 16 * i;
            uint8_t type = e[4];

            if (type == 0x04 || type == 0x06 || type == 0x0E || type == 0x0B || type == 0x0C)
                part = le32(e + 8);
        }
        if (!part)
            return E_NOFS;
        if ((r = read_sector(part)))
            return r;
        if (!is_boot_sector(sec))
            return E_NOFS;
    }
    v.spc = sec[13];
    reserved = le16(sec + 14);
    fats = sec[16];
    entries = le16(sec + 17);
    total = le16(sec + 19) ? le16(sec + 19) : le32(sec + 32);
    fat_size = le16(sec + 22) ? le16(sec + 22) : le32(sec + 36);

    v.fat_lba = part + reserved;
    v.root_lba = v.fat_lba + fats * fat_size;
    v.root_sectors = (entries * 32 + 511) / 512;
    v.data_lba = v.root_lba + v.root_sectors;
    v.clusters = (total - (v.data_lba - part)) / v.spc;
    if (v.clusters < 4085)
        return E_FAT12;
    v.fat32 = v.clusters >= 65525;
    v.root_cluster = v.fat32 ? le32(sec + 44) : 0;
    v.fats = fats;
    v.fat_size = fat_size;
    v.fsinfo_lba = v.fat32 && le16(sec + 48) ? part + le16(sec + 48) : 0;
    return 0;
}

const char *fat_type(void)
{
    return v.fat32 ? "FAT32" : "FAT16";
}

/* The cluster after @c, or 0 at the end of the chain (or on an error). */
static uint32_t next(uint32_t c)
{
    uint32_t off = c * (v.fat32 ? 4 : 2), n;

    if (read_sector(v.fat_lba + off / 512))
        return 0;
    n = v.fat32 ? le32(sec + off % 512) & 0x0FFFFFFFu : le16(sec + off % 512);
    return n >= 2 && n < v.clusters + 2 ? n : 0;
}

static uint32_t cluster_lba(uint32_t c)
{
    return v.data_lba + (c - 2) * v.spc;
}

/* Call @fn for each file and directory in a directory until it returns
 * non-zero: @dir is the directory's first cluster, or 0 for the root.
 * @fn must not read sectors: @e points into sec[]. */
static int walk(uint32_t dir, int (*fn)(const uint8_t *e, void *ctx), void *ctx)
{
    uint32_t cluster = dir ? dir : v.root_cluster;
    uint32_t lba = v.root_lba, left = dir ? 0 : v.root_sectors;
    uint32_t sectors = 0;
    int r;

    for (;;) {
        if (++sectors > 4096)
            return 0;                   /* 2 MiB, more than a directory can hold: a loop */
        if (!left) {                    /* FAT32: on to the next cluster */
            if (cluster < 2)
                return 0;
            lba = cluster_lba(cluster);
            left = v.spc;
            cluster = next(cluster);
        }
        if ((r = read_sector(lba)))
            return r;
        for (int i = 0; i < 512; i += 32) {
            const uint8_t *e = sec + i;

            if (e[0] == 0)
                return 0;               /* end of the directory */
            if (e[0] == 0xE5 || (e[11] & 0x0F) == 0x0F || e[11] & 0x08)
                continue;               /* deleted, long-name part, volume label */
            if ((r = fn(e, ctx)))
                return r;
        }
        lba++;
        left--;
    }
}

struct find {
    char name[11];
    int want_dir;
    uint32_t cluster, size;
};

static int match(const uint8_t *e, void *ctx)
{
    struct find *f = ctx;

    for (int i = 0; i < 11; i++)
        if (e[i] != (uint8_t)f->name[i])
            return 0;
    if (!(e[11] & 0x10) != !f->want_dir)
        return 0;                       /* a file where a directory is wanted, or the reverse */
    f->cluster = le16(e + 26) | (v.fat32 ? le16(e + 20) << 16 : 0);
    f->size = le32(e + 28);
    return 1;
}

/* "boot.bin" -> "BOOT    BIN" */
static void name83(const char *name, char *out)
{
    int i = 0;

    memset(out, ' ', 11);
    for (; *name && *name != '.' && i < 8; name++)
        out[i++] = *name >= 'a' && *name <= 'z' ? *name - 32 : *name;
    if (*name == '.')
        for (name++, i = 8; *name && i < 11; name++)
            out[i++] = *name >= 'a' && *name <= 'z' ? *name - 32 : *name;
}

int fat_find(const char *name, uint32_t *cluster, uint32_t *size)
{
    return fat_find_in(0, name, 0, cluster, size);
}

int fat_find_in(uint32_t dir, const char *name, int want_dir, uint32_t *cluster, uint32_t *size)
{
    struct find f;
    int r;

    f.want_dir = want_dir;
    name83(name, f.name);
    r = walk(dir, match, &f);
    if (r < 0)
        return r;
    if (!r)
        return E_NOFILE;
    *cluster = f.cluster;
    *size = f.size;
    return 0;
}

static int show(const uint8_t *e, void *ctx)
{
    char name[13];
    int n = 0;

    for (int i = 0; i < 8 && e[i] != ' '; i++)
        name[n++] = e[i];
    if (e[8] != ' ') {
        name[n++] = '.';
        for (int i = 8; i < 11 && e[i] != ' '; i++)
            name[n++] = e[i];
    }
    name[n] = 0;
    if (e[11] & 0x10)
        say("  %12s  <dir>\n", name);
    else
        say("  %12s  %u bytes\n", name, (unsigned)le32(e + 28));
    return ++*(int *)ctx >= 6;          /* the first six entries */
}

void fat_list(void)
{
    int shown = 0;

    walk(0, show, &shown);
}

int fat_load(uint32_t cluster, uint32_t size, uint8_t *dest, uint32_t room)
{
    uint32_t sectors = (size + 511) / 512;

    if (!size)
        return E_EMPTY;
    if (sectors * 512 > room)
        return E_TOOBIG;
    while (sectors) {
        uint32_t first = cluster, n = 1, count, nx;
        int r;

        if (cluster < 2)
            return E_CHAIN;
        /* one transfer for a run of consecutive clusters */
        while (n * v.spc < sectors && (nx = next(cluster)) == cluster + 1) {
            cluster = nx;
            n++;
        }
        count = n * v.spc < sectors ? n * v.spc : sectors;
        if ((r = sd_read(cluster_lba(first), count, dest)))
            return r;
        dest += count * 512;
        sectors -= count;
        if (sectors)
            cluster = next(cluster);
    }
    return 0;
}

#ifdef FAT_WRITE
/*
 * Writing (FAT_WRITE). fat_write() replaces
 * or creates a file in a directory, in an order that keeps the old file
 * whole until the new one is complete:
 *
 *   1. a new cluster chain, the data written and read back;
 *   2. the directory entry pointed at the new chain (one sector write);
 *   3. the old chain freed.
 *
 * Power lost before 2 leaves the old file and some lost clusters; after 2,
 * the new file and perhaps the old chain still marked in use. FAT sectors
 * go to every FAT copy. On FAT32 the FSInfo free count is set to "unknown".
 */
static int dirty;                       /* sec[] changed, not yet written */
static uint32_t hint = 2;               /* where to look for a free cluster */
static uint8_t vbuf[32 * 512] __attribute__((aligned(4)));     /* read-back */

static int write_back(void)
{
    int r = 0;

    if (!dirty)
        return 0;
    dirty = 0;
    if (cached >= v.fat_lba && cached < v.fat_lba + v.fat_size) {
        for (uint32_t i = 0; i < v.fats && !r; i++)
            r = sd_write(cached + i * v.fat_size, 1, sec);
        return r;
    }
    return sd_write(cached, 1, sec);
}

static void put16(uint8_t *p, uint32_t x)
{
    p[0] = x;
    p[1] = x >> 8;
}

static void put32(uint8_t *p, uint32_t x)
{
    put16(p, x);
    put16(p + 2, x >> 16);
}

static int fat_get(uint32_t c, uint32_t *val)
{
    uint32_t off = c * (v.fat32 ? 4 : 2);
    int r = read_sector(v.fat_lba + off / 512);

    if (!r)
        *val = v.fat32 ? le32(sec + off % 512) & 0x0FFFFFFFu : le16(sec + off % 512);
    return r;
}

static int fat_set(uint32_t c, uint32_t val)
{
    uint32_t off = c * (v.fat32 ? 4 : 2);
    int r = read_sector(v.fat_lba + off / 512);
    uint8_t *p = sec + off % 512;

    if (r)
        return r;
    if (v.fat32)
        put32(p, (le32(p) & 0xF0000000u) | (val & 0x0FFFFFFFu));
    else
        put16(p, val);
    dirty = 1;
    return 0;
}

static uint32_t eoc(void)
{
    return v.fat32 ? 0x0FFFFFFFu : 0xFFFFu;
}

/* a free cluster, marked as the end of a chain and linked after @prev */
static int alloc(uint32_t prev, uint32_t *out)
{
    for (uint32_t i = 0; i < v.clusters; i++) {
        uint32_t c = 2 + (hint - 2 + i) % v.clusters, e;
        int r;

        if ((r = fat_get(c, &e)))
            return r;
        if (e)
            continue;
        if ((r = fat_set(c, eoc())) || (prev && (r = fat_set(prev, c))))
            return r;
        hint = c + 1;
        *out = c;
        return 0;
    }
    return E_FULL;
}

static int free_chain(uint32_t c)
{
    for (uint32_t n = 0; c >= 2 && c < v.clusters + 2 && n < v.clusters; n++) {
        uint32_t nx;
        int r;

        if ((r = fat_get(c, &nx)) || (r = fat_set(c, 0)))
            return r;
        c = nx;
    }
    return 0;
}

/* write @count sectors at @lba from @p and read them back */
static int write_run(uint32_t lba, uint32_t count, const uint8_t *p)
{
    int r;

    if ((r = sd_write(lba, count, p)))
        return r;
    while (count) {
        uint32_t n = count > 32 ? 32 : count;

        if ((r = sd_read(lba, n, vbuf)))
            return r;
        for (uint32_t i = 0; i < n * 512; i++)
            if (vbuf[i] != p[i])
                return E_VERIFY;
        lba += n;
        p += n * 512;
        count -= n;
    }
    return 0;
}

/* the data in a new chain; @first gets its first cluster (0 if empty) */
static int write_chain(const uint8_t *data, uint32_t size, uint32_t *first)
{
    uint32_t bytes = v.spc * 512, prev = 0, run_start = 0, run_len = 0;
    const uint8_t *run_data = data;
    static uint8_t tail[512] __attribute__((aligned(4)));
    int r;

    *first = 0;
    for (uint32_t off = 0; off < size; off += bytes) {
        uint32_t c;

        if ((r = alloc(prev, &c)))
            return r;
        if (!*first)
            *first = c;
        if (run_len && c == prev + 1) {
            run_len++;
        } else {
            if (run_len && (r = write_run(cluster_lba(run_start), run_len * v.spc, run_data)))
                return r;
            run_start = c;
            run_len = 1;
            run_data = data + off;
        }
        prev = c;
    }
    if (!run_len)
        return 0;
    /* the last run: whole sectors from @data, the last part through tail[] */
    {
        uint32_t left = size - (run_data - data);
        uint32_t whole = left / 512, rest = left % 512;

        if (whole && (r = write_run(cluster_lba(run_start), whole, run_data)))
            return r;
        if (rest) {
            memset(tail, 0, sizeof tail);
            memcpy(tail, run_data + whole * 512, rest);
            if ((r = write_run(cluster_lba(run_start) + whole, 1, tail)))
                return r;
        }
    }
    return 0;
}

/* Where @name83 is in directory @dir (0: the root), or the first free slot. */
static int dir_slot(uint32_t dir, const char *n83, uint32_t *lba_out, int *index, int *found)
{
    uint32_t cluster = dir ? dir : v.root_cluster;
    uint32_t lba = v.root_lba, left = dir ? 0 : v.root_sectors;
    int have_free = 0, r;

    *found = 0;
    for (uint32_t sectors = 0; sectors < 4096; sectors++) {
        if (!left) {
            if (cluster < 2)
                break;
            lba = cluster_lba(cluster);
            left = v.spc;
            cluster = next(cluster);
        }
        if ((r = read_sector(lba)))
            return r;
        for (int i = 0; i < 16; i++) {
            const uint8_t *e = sec + 32 * i;
            int k = 0;

            if (e[0] == 0 || e[0] == 0xE5) {
                if (!have_free) {
                    have_free = 1;
                    *lba_out = lba;
                    *index = i;
                }
                if (e[0] == 0)
                    return 0;           /* the end: no such file */
                continue;
            }
            if ((e[11] & 0x0F) == 0x0F || e[11] & 0x18)
                continue;               /* long-name part, label, directory */
            while (k < 11 && e[k] == (uint8_t)n83[k])
                k++;
            if (k == 11) {
                *lba_out = lba;
                *index = i;
                *found = 1;
                return 0;
            }
        }
        lba++;
        left--;
    }
    return have_free ? 0 : E_DIRFULL;
}

int fat_write(uint32_t dir, const char *name, const uint8_t *data, uint32_t size,
              uint16_t date, uint16_t time)
{
    char n83[11];
    uint32_t lba, first, old = 0;
    int index, found, r;
    uint8_t *e;

    name83(name, n83);
    /* is there room in the directory? */
    if ((r = dir_slot(dir, n83, &lba, &index, &found)))
        return r;
    if ((r = write_chain(data, size, &first)))
        goto fail;
    /* point the entry at it: read the directory sector again (the cache
     * flushes the FAT first) */
    if ((r = read_sector(lba)))
        goto fail;
    e = sec + 32 * index;
    if (found) {
        old = le16(e + 26) | (v.fat32 ? le16(e + 20) << 16 : 0);
    } else {
        memset(e, 0, 32);
        memcpy(e, n83, 11);
        e[11] = 0x20;                   /* archive */
        put16(e + 14, time);            /* created */
        put16(e + 16, date);
    }
    put16(e + 18, date);                /* accessed */
    put16(e + 20, v.fat32 ? first >> 16 : 0);
    put16(e + 22, time);                /* written */
    put16(e + 24, date);
    put16(e + 26, first);
    put32(e + 28, size);
    dirty = 1;
    if ((r = write_back()))
        return r;
    if (old && old != first && (r = free_chain(old)))
        return r;
    if (v.fsinfo_lba && !(r = read_sector(v.fsinfo_lba)) &&
        le32(sec) == 0x41615252u && le32(sec + 484) == 0x61417272u) {
        put32(sec + 488, 0xFFFFFFFFu);  /* free count: unknown */
        dirty = 1;
    }
    return write_back();

fail:
    if (first)
        free_chain(first);              /* give the new chain back */
    write_back();
    return r;
}

/* Call @fn for each file and directory in directory @dir (0: the root). */
struct each {
    void (*fn)(const char *name, uint32_t size, int is_dir, void *ctx);
    void *ctx;
};

static int each_entry(const uint8_t *e, void *ctx)
{
    struct each *x = ctx;
    char name[13];
    int n = 0;

    for (int i = 0; i < 8 && e[i] != ' '; i++)
        name[n++] = e[i];
    if (e[8] != ' ') {
        name[n++] = '.';
        for (int i = 8; i < 11 && e[i] != ' '; i++)
            name[n++] = e[i];
    }
    name[n] = 0;
    x->fn(name, le32(e + 28), !!(e[11] & 0x10), x->ctx);
    return 0;
}

int fat_dir(uint32_t dir, void (*fn)(const char *name, uint32_t size, int is_dir, void *ctx),
            void *ctx)
{
    struct each x = { fn, ctx };

    return walk(dir, each_entry, &x);
}
#endif
