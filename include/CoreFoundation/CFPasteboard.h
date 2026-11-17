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

/* CFPasteboard.h

   Pasteboards shared by the processes of the container. A pasteboard has a name, a change count and a list of items;
   every item has flavors (uniform type identifiers) with data. The contents of a pasteboard are a "generation": the
   process that begins one owns it and is the only one that may add items and flavors to it, until another process
   begins the next generation. The data of a flavor may be promised: the owner supplies it when somebody asks for it.

   The pasteboards are kept by the pasteboard service (Mach service com.apple.pasteboard.1, program pboard), so
   processes without a display share them. See CFPasteboard_Private.h for the service.
*/

#ifndef __COREFOUNDATION_CFPASTEBOARD__
#define __COREFOUNDATION_CFPASTEBOARD__ 1

#include <CoreFoundation/CFBase.h>
#include <CoreFoundation/CFArray.h>
#include <CoreFoundation/CFData.h>
#include <CoreFoundation/CFString.h>
#include <CoreFoundation/CFURL.h>

CF_EXTERN_C_BEGIN

typedef struct __CFPasteboard *CFPasteboardRef;

typedef UInt64 CFPasteboardItemID;

typedef SInt32 CFPasteboardStatus;
enum {
	kCFPasteboardSuccess = 0,
	kCFPasteboardInvalid = -1,      // a parameter makes no sense
	kCFPasteboardUnavailable = -2,  // the pasteboard service cannot be reached
	kCFPasteboardBadItem = -3,      // the pasteboard has no such item
	kCFPasteboardBadFlavor = -4,    // the item has no such flavor
	kCFPasteboardBadIndex = -5,     // no item at that index
	kCFPasteboardNotOwner = -6,     // only the process that began the current generation may change it
	kCFPasteboardNoProvider = -7,   // a promise was not kept
	kCFPasteboardTooLarge = -8      // a limit of the service (flavor size, items, flavors, boards) is exceeded
};

typedef UInt32 CFPasteboardFlavorFlags;
enum {
	kCFPasteboardFlavorNoFlags = 0,
	kCFPasteboardFlavorSenderOnly = (1 << 0),
	kCFPasteboardFlavorSenderTranslated = (1 << 1),
	kCFPasteboardFlavorNotSaved = (1 << 2),
	kCFPasteboardFlavorRequestOnly = (1 << 3),
	kCFPasteboardFlavorSystemTranslated = (1 << 8),
	kCFPasteboardFlavorPromised = (1 << 9),         // reported by CFPasteboardGetDataFlags for a visible promise
	kCFPasteboardFlavorPromiseVisible = (1 << 16)   // given with a promise: report it as kCFPasteboardFlavorPromised
};

/* The owner of a promise. 'provide' is called (in the owning process, on an arbitrary thread) when somebody wants the
   data: it hands the data over with CFPasteboardSetData and returns kCFPasteboardSuccess. 'ownerChanged' is called when
   another process begins a new generation, which discards the promises. 'release' is called with the info pointer when
   the promise is not needed any more (kept, replaced or discarded). 'reserved' must be NULL. Any of the callbacks but
   'provide' may be NULL. */
typedef struct {
	CFIndex version;    // 0
	CFPasteboardStatus (*provide)(CFPasteboardRef pasteboard, CFPasteboardItemID item, CFStringRef flavor, void *info);
	void *reserved;
	void (*ownerChanged)(CFPasteboardRef pasteboard, void *info);
	void (*release)(void *info);
} CFPasteboardProviderCallbacks;

CF_EXPORT const CFStringRef kCFPasteboardGeneral;   // "Apple CFPasteboard general"
CF_EXPORT const CFStringRef kCFPasteboardFind;      // "Apple CFPasteboard find"
CF_EXPORT const CFStringRef kCFPasteboardFont;
CF_EXPORT const CFStringRef kCFPasteboardRuler;
CF_EXPORT const CFStringRef kCFPasteboardDrag;

CF_EXPORT CFTypeID CFPasteboardGetTypeID(void);

/* The pasteboard of that name (1 to 255 bytes of UTF-8), made on first use; NULL for a bad name. */
CF_EXPORT CFPasteboardRef CFPasteboardCreate(CFAllocatorRef allocator, CFStringRef name);
/* A pasteboard that no other process can see; NULL if the service cannot be reached or has no room. */
CF_EXPORT CFPasteboardRef CFPasteboardCreateUnique(CFAllocatorRef allocator);
CF_EXPORT CFStringRef CFPasteboardCopyName(CFPasteboardRef pasteboard);
/* Gives a unique pasteboard back to the service, and drops the promises this process made on the pasteboard. */
CF_EXPORT void CFPasteboardReleaseGlobally(CFPasteboardRef pasteboard);

/* The number of generations of the pasteboard so far; 0 if it has none (or the service cannot be reached). */
CF_EXPORT CFIndex CFPasteboardGetChangeCount(CFPasteboardRef pasteboard);
/* Discards the contents and makes this process the owner of the pasteboard; returns the new change count, 0 on failure. */
CF_EXPORT CFIndex CFPasteboardBeginGeneration(CFPasteboardRef pasteboard);

CF_EXPORT CFPasteboardStatus CFPasteboardAddItem(CFPasteboardRef pasteboard, CFPasteboardItemID *item);
CF_EXPORT CFPasteboardStatus CFPasteboardGetItemCount(CFPasteboardRef pasteboard, CFIndex *count);
CF_EXPORT CFPasteboardStatus CFPasteboardGetItemAtIndex(CFPasteboardRef pasteboard, CFIndex index, CFPasteboardItemID *item);
CF_EXPORT CFPasteboardStatus CFPasteboardCopyFlavorsForItem(CFPasteboardRef pasteboard, CFPasteboardItemID item, CFArrayRef *flavors);

/* Putting a flavor on an item that does not exist yet makes the item. Data replaces what the flavor had, a promise included. */
CF_EXPORT CFPasteboardStatus CFPasteboardSetData(CFPasteboardRef pasteboard, CFPasteboardItemID item, CFStringRef flavor, CFDataRef data, CFPasteboardFlavorFlags flags);
CF_EXPORT CFPasteboardStatus CFPasteboardPromiseData(CFPasteboardRef pasteboard, CFPasteboardItemID item, CFStringRef flavor, CFPasteboardFlavorFlags flags, const CFPasteboardProviderCallbacks *callbacks, void *info);
/* Asks the owner for the data of a promised flavor, and gives up if the owner does not answer in about ten seconds. */
CF_EXPORT CFPasteboardStatus CFPasteboardCopyData(CFPasteboardRef pasteboard, CFPasteboardItemID item, CFStringRef flavor, CFDataRef *data);
CF_EXPORT CFPasteboardStatus CFPasteboardGetDataFlags(CFPasteboardRef pasteboard, CFPasteboardItemID item, CFStringRef flavor, CFPasteboardFlavorFlags *flags);
CF_EXPORT Boolean CFPasteboardIsDataPromised(CFPasteboardRef pasteboard, CFPasteboardItemID item, CFStringRef flavor);
CF_EXPORT CFPasteboardStatus CFPasteboardResolveAllPromisedData(CFPasteboardRef pasteboard);

/* Where the contents are to be pasted (a location chosen by the user, as for drags); set by the owner, discarded with the generation. */
CF_EXPORT CFPasteboardStatus CFPasteboardCopyPasteLocation(CFPasteboardRef pasteboard, CFURLRef *location);
CF_EXPORT CFPasteboardStatus CFPasteboardSetPasteLocation(CFPasteboardRef pasteboard, CFURLRef location);

CF_EXTERN_C_END

#endif /* __COREFOUNDATION_CFPASTEBOARD__ */
