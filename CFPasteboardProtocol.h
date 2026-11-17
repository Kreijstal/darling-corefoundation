/*
 * This file is part of Darling.
 *
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Darling is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Darling is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Darling.  If not, see <http://www.gnu.org/licenses/>.
 */

/* CFPasteboardProtocol.h

   The messages between CFPasteboard (in every process) and the pasteboard service. XPC dictionaries over the Mach
   service; every request is answered with a dictionary that has CFPB_KEY_STATUS (a CFPasteboardStatus). The service
   sends CFPB_OP_PROVIDE (answered with a status) and CFPB_OP_OWNER_CHANGED (not answered) to the owner of a pasteboard.
   Private to CoreFoundation and the tests; not installed.
*/

#ifndef __COREFOUNDATION_CFPASTEBOARDPROTOCOL__
#define __COREFOUNDATION_CFPASTEBOARDPROTOCOL__ 1

#include <xpc/xpc.h>

#define CFPB_SERVICE_NAME "com.apple.pasteboard.1"

#define CFPB_KEY_OP        "op"  // int64
#define CFPB_KEY_NAME      "name"      // string: pasteboard name, 1 to 255 bytes
#define CFPB_KEY_ITEM      "item"      // uint64: item identifier (not 0)
#define CFPB_KEY_FLAVOR    "flavor"    // string: 1 to 255 bytes
#define CFPB_KEY_FLAGS     "flags"     // int64: CFPasteboardFlavorFlags (0 to UINT32_MAX)
#define CFPB_KEY_DATA      "data"      // data
#define CFPB_KEY_INDEX     "index"     // int64: 0 based
#define CFPB_KEY_LOCATION  "location"  // string: URL, up to 4096 bytes
#define CFPB_KEY_STATUS    "status"    // int64
#define CFPB_KEY_CHANGE    "change"    // int64: change count; count of items for CFPB_OP_COUNT
#define CFPB_KEY_ITEM_OUT  "item"
#define CFPB_KEY_FLAVORS   "flavors"   // array of strings
#define CFPB_KEY_PROMISED  "promised"  // bool

enum {
	CFPB_OP_CREATE_UNIQUE = 1,  // -> name
	CFPB_OP_BEGIN,              // name -> change
	CFPB_OP_CHANGE_COUNT,       // name -> change (0: no such pasteboard)
	CFPB_OP_ADD_ITEM,           // name -> item
	CFPB_OP_COUNT,              // name -> change (the count)
	CFPB_OP_ITEM_AT,            // name, index -> item
	CFPB_OP_FLAVORS,            // name, item -> flavors
	CFPB_OP_FLAGS,              // name, item, flavor -> flags, promised
	CFPB_OP_DATA,               // name, item, flavor -> data (asks the owner if the flavor is promised)
	CFPB_OP_SET,                // name, item, flavor, flags, data
	CFPB_OP_PROMISE,            // name, item, flavor, flags
	CFPB_OP_SET_LOCATION,       // name, [location]
	CFPB_OP_COPY_LOCATION,      // name -> [location]
	CFPB_OP_RELEASE,            // name

	CFPB_OP_PROVIDE = 100,      // service to owner: name, item, flavor
	CFPB_OP_OWNER_CHANGED       // service to owner: name
};

/* limits of the service */
#define CFPB_MAX_NAME_BYTES      255
#define CFPB_MAX_LOCATION_BYTES  4096
#define CFPB_MAX_FLAVOR_BYTES    ((size_t)256 << 20)
#define CFPB_MAX_BOARD_BYTES     ((size_t)512 << 20)
#define CFPB_MAX_TOTAL_BYTES     ((size_t)2048 << 20)
#define CFPB_MAX_ITEMS           4096
#define CFPB_MAX_FLAVORS         512
#define CFPB_MAX_BOARDS          4096
#define CFPB_MAX_UNIQUE_PER_CLIENT 512
#define CFPB_PROVIDE_TIMEOUT_SECONDS 10

#define CFPB_UNIQUE_PREFIX "CFPasteboardUnique-"

#endif
