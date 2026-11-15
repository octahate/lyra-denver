"""Read a FAT16/FAT32 directory tree through a supplied sector reader."""
import struct

SECTOR = 512
FAT_PARTITIONS = {0x04, 0x06, 0x0B, 0x0C, 0x0E}
LFN_OFFSETS = (1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30)


def u16(data, off):
    return struct.unpack_from('<H', data, off)[0]


def u32(data, off):
    return struct.unpack_from('<I', data, off)[0]


def short_name(entry):
    if entry[0] == 0x05:
        entry = b'\xe5' + entry[1:]
    base, ext = entry[:8].rstrip(b' ').decode('cp437'), entry[8:11].rstrip(b' ').decode('cp437')
    if entry[12] & 8:
        base = base.lower()
    if entry[12] & 16:
        ext = ext.lower()
    return f'{base}.{ext}' if ext else base


def long_name(entries, short):
    if not entries:
        return None
    count = entries[0][0] & 31
    if not 1 <= count <= 20 or len(entries) != count or entries[0][0] != (0x40 | count):
        return None
    checksum = 0
    for byte in short[:11]:
        checksum = (((checksum & 1) << 7) + (checksum >> 1) + byte) & 255
    if any(entry[0] != (count - i | (0x40 if i == 0 else 0)) or entry[13] != checksum
           or entry[12] != 0 or u16(entry, 26) != 0 for i, entry in enumerate(entries)):
        return None
    units = [u16(entry, offset) for entry in reversed(entries) for offset in LFN_OFFSETS]
    end = units.index(0) if 0 in units else len(units)
    if not 0 < end <= 255 or 0xffff in units[:end]:
        return None
    try:
        return struct.pack(f'<{end}H', *units[:end]).decode('utf-16-le')
    except UnicodeDecodeError:
        return None


class FatVolume:
    def __init__(self, read_sector, boot, start, capacity):
        self.read_sector = read_sector
        self.start = start
        if boot[510:512] != b'\x55\xaa' or boot[0] not in (0xeb, 0xe9) or u16(boot, 11) != SECTOR:
            raise ValueError('Expected a 512-byte FAT boot sector')
        self.cluster_sectors = boot[13]
        reserved, fats, root_entries = u16(boot, 14), boot[16], u16(boot, 17)
        total = u16(boot, 19) or u32(boot, 32)
        fat16_sectors = u16(boot, 22)
        fat_sectors = fat16_sectors or u32(boot, 36)
        self.root_count = (root_entries * 32 + SECTOR - 1) // SECTOR
        data_start = reserved + fats * fat_sectors + self.root_count
        if (self.cluster_sectors not in (1, 2, 4, 8, 16, 32, 64, 128) or not reserved
                or fats not in (1, 2) or not fat_sectors or not data_start < total <= capacity):
            raise ValueError('Invalid FAT volume geometry')
        self.cluster_count = (total - data_start) // self.cluster_sectors
        if self.cluster_count < 4085:
            raise ValueError('FAT12 is outside the scope of this indexer')
        self.kind = 'FAT16' if self.cluster_count < 65525 else 'FAT32'
        if (self.kind == 'FAT16') != bool(fat16_sectors and root_entries):
            raise ValueError('FAT directory layout does not match the volume size')
        if self.kind == 'FAT32' and (fat16_sectors or root_entries or self.cluster_count >= 0x0ffffff5):
            raise ValueError('Invalid FAT32 root or cluster count')
        self.fat_width = 2 if self.kind == 'FAT16' else 4
        if (self.cluster_count + 2) * self.fat_width > fat_sectors * SECTOR:
            raise ValueError('FAT is too small for the reported cluster count')
        flags = u16(boot, 40) if self.kind == 'FAT32' else 0
        active = flags & 15 if flags & 128 else 0
        if active >= fats:
            raise ValueError('Invalid active FAT')
        self.fat_start = start + reserved + active * fat_sectors
        self.root_start = start + reserved + fats * fat_sectors
        self.data_start = start + data_start
        self.root_cluster = u32(boot, 44) & 0x0fffffff if self.kind == 'FAT32' else 0
        self.cluster_end = min(self.cluster_count + 2, 0xfff0 if self.kind == 'FAT16' else 0x0ffffff0)
        if self.kind == 'FAT32' and not 2 <= self.root_cluster < self.cluster_end:
            raise ValueError('Invalid FAT32 root cluster')

    @classmethod
    def detect(cls, read_sector, capacity):
        boot = read_sector(0)
        try:
            return cls(read_sector, boot, 0, capacity)
        except ValueError as direct_error:
            if boot[510:512] != b'\x55\xaa':
                raise ValueError('Card sector 0 has neither a FAT boot sector nor an MBR signature') from direct_error
            for offset in range(446, 510, 16):
                kind, start, length = boot[offset + 4], u32(boot, offset + 8), u32(boot, offset + 12)
                if kind in FAT_PARTITIONS and 0 < start < start + length <= capacity:
                    return cls(read_sector, read_sector(start), start, length)
            raise ValueError(f'No supported FAT16/FAT32 partition found ({direct_error})') from direct_error

    def directory_sectors(self, cluster):
        if cluster == 0 and self.kind == 'FAT16':
            yield from range(self.root_start, self.root_start + self.root_count)
            return
        visited = set()
        while True:
            if not 2 <= cluster < self.cluster_end or cluster in visited:
                raise ValueError(f'Invalid or cyclic FAT directory chain at cluster {cluster}')
            visited.add(cluster)
            start = self.data_start + (cluster - 2) * self.cluster_sectors
            yield from range(start, start + self.cluster_sectors)
            sector, off = divmod(cluster * self.fat_width, SECTOR)
            fat = self.read_sector(self.fat_start + sector)
            if self.kind == 'FAT16':
                cluster, end = u16(fat, off), 0xfff8
            else:
                cluster, end = u32(fat, off) & 0x0fffffff, 0x0ffffff8
            if cluster >= end:
                return

    def entries(self, cluster):
        long_entries = []
        for sector in self.directory_sectors(cluster):
            data = self.read_sector(sector)
            for offset in range(0, SECTOR, 32):
                entry = data[offset:offset + 32]
                attr = entry[11]
                if entry[0] == 0:
                    return
                if entry[0] == 0xe5:
                    long_entries.clear()
                    continue
                if attr == 0x0f:
                    if entry[0] & 0x40 or len(long_entries) == 20:
                        long_entries.clear()
                    long_entries.append(entry)
                    continue
                short = short_name(entry)
                name = long_name(long_entries, entry) or short
                long_entries.clear()
                if attr & 8 or short in ('.', '..'):
                    continue
                if not name or not short or name in ('.', '..') or any(c in name + short for c in '/\\\0'):
                    raise ValueError('Invalid name in FAT directory')
                first = u16(entry, 26)
                if self.kind == 'FAT32':
                    first |= (u16(entry, 20) & 0x0fff) << 16
                yield name, short, bool(attr & 16), first, u32(entry, 28)

    def catalog(self, suffixes):
        pending = [(self.root_cluster, '', '')]
        visited = set()
        tracks = []
        files = 0
        while pending:
            cluster, prefix, short_prefix = pending.pop()
            if cluster in visited:
                raise ValueError(f'Repeated FAT directory cluster {cluster}')
            visited.add(cluster)
            for name, short, directory, first, size in self.entries(cluster):
                path, short_path = prefix + name, short_prefix + short
                if directory:
                    if not 2 <= first < self.cluster_end:
                        raise ValueError(f'Invalid directory cluster for {path}')
                    pending.append((first, path + '/', short_path + '/'))
                else:
                    files += 1
                    if '.' in name and '.' + name.rsplit('.', 1)[-1].lower() in suffixes:
                        tracks.append({'path': path, 'short_path': short_path, 'bytes': size})
        return {'filesystem': self.kind, 'partition_start': self.start, 'directories': len(visited),
                'files_seen': files, 'tracks': sorted(tracks, key=lambda track: track['path'].casefold())}
