/*****************************************************************************\
     Snes9x - Portable Super Nintendo Entertainment System (TM) emulator.
                This file is licensed under the Snes9x License.
   For further information, consult the LICENSE file in the root directory.
\*****************************************************************************/

#ifndef _TILE_H_
#define _TILE_H_

void S9xInitTileRenderer (void);
void S9xSelectTileRenderers (int, bool8, bool8);
void S9xSelectTileConverter (int, bool8, bool8, bool8);
#ifdef _EE
uint8 S9xConvertTile2 (uint8 *pCache, uint32 TileAddr, uint32 Tile);
uint8 S9xConvertTile4 (uint8 *pCache, uint32 TileAddr, uint32 Tile);
#endif

#endif
