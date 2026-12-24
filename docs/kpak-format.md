# The kpak container format (v3)

A `.kpak` file holds one target's assets. The `pack_target` rule writes it, along with
an index file next to it, `<target>.kpak.json`.

## Layout

All integers are little-endian. The magic carries the version: "KPAK3" marks this
layout. (KPAK2 stored each asset raw after a 45-byte header and 36-byte entries; KPAK1
had no header.)

```
offset 0     magic: "KPAK3\0\0\0"                  (8 bytes)
offset 8     u32 asset_count
offset 12    u32 block_count
offset 16    u32 block_size                        (262144)
offset 20    u32 zstd level                        (3)
offset 24    u64 asset_table_offset                (80)
offset 32    u64 block_table_offset
offset 40    u64 data_offset
offset 48    u8[32] build_hash                     (BLAKE3 of the asset table's bytes)
then         asset table[asset_count]:             (80 bytes each)
                 bytes[16]  asset id (the raw 128-bit id: High u64 LE,
                            Low u64 LE; its canonical hex form is
                            hex(High)+hex(Low))
                 bytes[32]  content hash (BLAKE3 of the asset's bytes)
                 u64        raw size
                 u64        stored offset (from file start)
                 u64        stored size (the sum of its blocks)
                 u32        asset type (the number its cook reported: the
                            action's `asset_type`, else its dyndep's "type";
                            0 when neither says)
                 u32        first block (its index in the block table)
then         block table[block_count]: u32 stored size of each block
then         blocks
```

The asset table is sorted by asset id, ascending (High, then Low), and the blocks follow
in the same order. An asset is cut into blocks of `block_size` of its own bytes, the last
one shorter; it has `ceil(raw / block_size)` blocks, numbered from its first block, and
no block holds two assets' bytes. A block's stored offset is the asset's stored offset
plus the stored sizes of its earlier blocks.

Every block is one complete zstd frame with the content size and zstd's content
checksum. A block decodes on its own, so a reader that needs a range decodes only the
blocks that cover it, and a damaged block fails to decode or fails its checksum. zstd
keeps a block raw inside the frame when compressing it does not pay.

The writer compresses with one thread per block, so the bytes do not depend on how many
threads ran. Two builds of the same assets give the same pack, byte for byte. An asset
whose content hash and raw size match an asset of the pack being replaced (with the same
block size and level) keeps that asset's stored blocks, so a build after one edit
compresses only the edited assets. Changing one asset changes its own blocks, its own
table row, and the stored offsets of the assets after it; no other asset's stored bytes
change.

The build hash is BLAKE3 over the asset table's bytes, which hold every id, type, size
and content hash. Two builds of the same content with the same cook settings get the
same hash, and any change to any asset changes it. A game can compare build hashes at a
network handshake, and then refer to assets over the wire by their position in the
table (a u32).

## Index JSON (format 2)

```json
{
  "format": 2,
  "assets": [
    {"id": "<64-hex>", "path": ".kiln/out/<config>/assets/<plugin>/<rel>",
     "offset": 9472, "size": 3021, "raw": 12345, "tags": ["Mesh"]}
  ],
  "tags": ["Mesh", "Scene"],
  "omitted_by_tags": 119
}
```

- `offset` and `size` are the asset's stored span in the pack; `raw` is its size
  decoded.
- An asset packed as it is (an action whose `asset` is one of its own inputs) is listed
  under its committed source path, with the id its action or dyndep states.
- An entry has `tags` only when its asset has any.
- The top-level `tags` (the target's `pack.tags`, sorted) and `omitted_by_tags` (how
  many assets those tags left out) appear only when the target declares `pack.tags`.
- One id names one asset. Two assets with the same id fail the pack.

An asset's id is stable as long as its plugin-relative source path stays the same.
Renaming or moving the source changes the id, because a cooked asset's identity comes
from that path, not from its content.

The table has no paths, so the index is where a runtime maps a path to an id.

## Reading a pack

Read the header, the asset table and the block table once. Find an asset by id with a
binary search of the asset table. To read bytes `[begin, end)` of an asset, read the
stored span of blocks `begin / block_size` to `(end - 1) / block_size` and decode each
block into its place. A runtime should load the tables once at startup and read blocks
when it needs them.
