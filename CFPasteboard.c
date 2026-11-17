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

/*
 * CFPasteboard: named pasteboards shared by the processes of the container.
 *
 * The pasteboards live in the pasteboard service (the pboard program, __CFPasteboardRunService below), which every
 * process reaches over XPC on the Mach service com.apple.pasteboard.1 (launchd starts the service on the first
 * lookup). Each process has one connection to the service; the service tells a connection apart from the others, so
 * "the owner of a pasteboard" is a process, not a CFPasteboardRef: two refs of one name in a process share ownership.
 *
 * Promises: the owner of a generation may promise the data of a flavor instead of giving it. The promise stays in the
 * owning process (CFPasteboardPromiseData keeps the callbacks here) and the service remembers only that the flavor
 * is promised. A reader's request for the data goes to the service, which asks the owning process over its connection
 * (CFPB_OP_PROVIDE); the provider callback runs on a global dispatch queue in the owner, hands the data to the service
 * with CFPasteboardSetData, and the service answers every reader that waits for it. The service does not block while
 * it waits: other clients are served, an owner that dies or does not answer within CFPB_PROVIDE_TIMEOUT_SECONDS
 * makes the readers fail (kCFPasteboardNoProvider). A read by the owning process itself calls the provider directly.
 * When another process begins a generation the service tells the previous owner (CFPB_OP_OWNER_CHANGED), which calls
 * the ownerChanged callbacks and gives its promises up.
 *
 * The service holds data of every client of the container, so it bounds everything a client can make it keep or do
 * (see the CFPB_MAX_* limits in CFPasteboardProtocol.h) and checks every field of every request.
 */

#include <CoreFoundation/CFPasteboard_Private.h>
#include <CoreFoundation/CFRuntime.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "CFPasteboardProtocol.h"

const CFStringRef kCFPasteboardGeneral = CFSTR("Apple CFPasteboard general");
const CFStringRef kCFPasteboardFind = CFSTR("Apple CFPasteboard find");
const CFStringRef kCFPasteboardFont = CFSTR("Apple CFPasteboard font");
const CFStringRef kCFPasteboardRuler = CFSTR("Apple CFPasteboard ruler");
const CFStringRef kCFPasteboardDrag = CFSTR("Apple CFPasteboard drag");

/* ======================================================================== */
/* The client: what every process has                                        */
/* ======================================================================== */

struct __CFPasteboard {
	CFRuntimeBase _base;
	CFStringRef name;
	Boolean ownsUnique;   // made by CFPasteboardCreateUnique: given back to the service when this is deallocated
};

// A promise made by this process
typedef struct ProviderEntry {
	struct ProviderEntry *next;
	CFPasteboardRef pasteboard;   // retained
	CFPasteboardItemID item;
	CFStringRef flavor;           // retained
	CFPasteboardProviderCallbacks callbacks;
	void *info;
} ProviderEntry;

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;   // guards the connection and the promises
static xpc_connection_t gConnection;
static dispatch_queue_t gQueue;
static ProviderEntry *gEntries;

static CFTypeID __kCFPasteboardTypeID = _kCFRuntimeNotATypeID;

static void sendReleaseOf(CFStringRef name);

static void __CFPasteboardDeallocate(CFTypeRef cf) {
	CFPasteboardRef pb = (CFPasteboardRef)cf;
	if (pb->ownsUnique) sendReleaseOf(pb->name);
	CFRelease(pb->name);
}

static Boolean __CFPasteboardEqual(CFTypeRef a, CFTypeRef b) {
	return CFEqual(((CFPasteboardRef)a)->name, ((CFPasteboardRef)b)->name);
}

static CFHashCode __CFPasteboardHash(CFTypeRef cf) {
	return CFHash(((CFPasteboardRef)cf)->name);
}

static CFStringRef __CFPasteboardCopyDescription(CFTypeRef cf) {
	return CFStringCreateWithFormat(kCFAllocatorSystemDefault, NULL, CFSTR("<CFPasteboard %p [%p]>{name = %@}"), cf, CFGetAllocator(cf), ((CFPasteboardRef)cf)->name);
}

static const CFRuntimeClass __CFPasteboardClass = {
	0,
	"CFPasteboard",
	NULL,   // init
	NULL,   // copy
	__CFPasteboardDeallocate,
	__CFPasteboardEqual,
	__CFPasteboardHash,
	NULL,
	__CFPasteboardCopyDescription
};

CFTypeID CFPasteboardGetTypeID(void) {
	static dispatch_once_t once;
	dispatch_once(&once, ^{ __kCFPasteboardTypeID = _CFRuntimeRegisterClass(&__CFPasteboardClass); });
	return __kCFPasteboardTypeID;
}

// UTF-8 of a string of 1 to maxBytes bytes, malloc'd; NULL if the string is empty or longer
static char *copyUTF8(CFStringRef string, size_t maxBytes) {
	if (string == NULL) return NULL;
	char *buffer = malloc(maxBytes + 1);
	if (buffer == NULL) return NULL;
	if (!CFStringGetCString(string, buffer, (CFIndex)(maxBytes + 1), kCFStringEncodingUTF8) || buffer[0] == 0) {
		free(buffer);
		return NULL;
	}
	return buffer;
}

static CFStringRef createString(const char *utf8) {
	return CFStringCreateWithCString(kCFAllocatorDefault, utf8, kCFStringEncodingUTF8);
}

static void providerEntryDestroy(ProviderEntry *entry) {
	if (entry->callbacks.release != NULL) entry->callbacks.release(entry->info);
	CFRelease(entry->pasteboard);
	CFRelease(entry->flavor);
	free(entry);
}

// ---- the promises of this process ----

// Takes the promise of a flavor out of the table (the caller destroys it or puts it back)
static ProviderEntry *entryClaim(CFStringRef name, CFPasteboardItemID item, CFStringRef flavor) {
	ProviderEntry *found = NULL;
	pthread_mutex_lock(&gLock);
	for (ProviderEntry **link = &gEntries; *link != NULL; link = &(*link)->next) {
		ProviderEntry *e = *link;
		if (e->item == item && CFEqual(e->pasteboard->name, name) && CFEqual(e->flavor, flavor)) {
			*link = e->next;
			e->next = NULL;
			found = e;
			break;
		}
	}
	pthread_mutex_unlock(&gLock);
	return found;
}

static void entryAdd(ProviderEntry *entry) {
	pthread_mutex_lock(&gLock);
	entry->next = gEntries;
	gEntries = entry;
	pthread_mutex_unlock(&gLock);
}

// Gives up the promises on a pasteboard (all of them if name is NULL); tells their owners first if asked to
static void entriesDrop(CFStringRef name, Boolean notify) {
	ProviderEntry *dropped = NULL;
	pthread_mutex_lock(&gLock);
	for (ProviderEntry **link = &gEntries; *link != NULL;) {
		ProviderEntry *e = *link;
		if (name == NULL || CFEqual(e->pasteboard->name, name)) {
			*link = e->next;
			e->next = dropped;
			dropped = e;
		} else {
			link = &e->next;
		}
	}
	pthread_mutex_unlock(&gLock);
	if (notify) {
		// once for each pasteboard and info pointer
		for (ProviderEntry *e = dropped; e != NULL; e = e->next) {
			Boolean seen = false;
			for (ProviderEntry *before = dropped; before != e; before = before->next) {
				if (before->pasteboard == e->pasteboard && before->info == e->info) seen = true;
			}
			if (!seen && e->callbacks.ownerChanged != NULL) e->callbacks.ownerChanged(e->pasteboard, e->info);
		}
	}
	while (dropped != NULL) {
		ProviderEntry *e = dropped;
		dropped = e->next;
		providerEntryDestroy(e);
	}
}

// Runs the provider callback of a promise. Returns the callback's status, or kCFPasteboardNoProvider if there is no promise.
static CFPasteboardStatus entryProvide(CFStringRef name, CFPasteboardItemID item, CFStringRef flavor) {
	ProviderEntry *entry = entryClaim(name, item, flavor);
	if (entry == NULL) return kCFPasteboardNoProvider;
	CFPasteboardStatus status = entry->callbacks.provide(entry->pasteboard, item, flavor, entry->info);
	if (status == kCFPasteboardSuccess) {
		providerEntryDestroy(entry);
	} else {
		entryAdd(entry);   // asked again later
	}
	return status;
}

// ---- the connection ----

static void clientEvent(xpc_connection_t connection, xpc_object_t event);

static xpc_connection_t clientConnection(void) {
	pthread_mutex_lock(&gLock);
	if (gConnection == NULL) {
		if (gQueue == NULL) gQueue = dispatch_queue_create("com.apple.CFPasteboard.client", NULL);
		xpc_connection_t connection = xpc_connection_create_mach_service(CFPB_SERVICE_NAME, gQueue, 0);
		if (connection != NULL) {
			xpc_connection_set_event_handler(connection, ^(xpc_object_t event) { clientEvent(connection, event); });
			xpc_connection_resume(connection);
			gConnection = connection;
		}
	}
	xpc_connection_t connection = gConnection;
	pthread_mutex_unlock(&gLock);
	return connection;
}

static xpc_object_t messageCreate(int64_t op, CFStringRef name) {
	xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
	xpc_dictionary_set_int64(message, CFPB_KEY_OP, op);
	if (name != NULL) {
		char *utf8 = copyUTF8(name, CFPB_MAX_NAME_BYTES);
		if (utf8 != NULL) {
			xpc_dictionary_set_string(message, CFPB_KEY_NAME, utf8);
			free(utf8);
		}
	}
	return message;
}

// Sends the request and waits for the answer; releases the request. The reply (if wanted) is the caller's to release.
static CFPasteboardStatus messageSend(xpc_object_t message, xpc_object_t *replyOut) {
	if (replyOut != NULL) *replyOut = NULL;
	xpc_connection_t connection = clientConnection();
	CFPasteboardStatus status = kCFPasteboardUnavailable;
	if (connection != NULL) {
		xpc_object_t reply = xpc_connection_send_message_with_reply_sync(connection, message);
		if (reply != NULL && xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
			status = (CFPasteboardStatus)xpc_dictionary_get_int64(reply, CFPB_KEY_STATUS);
			if (replyOut != NULL) {
				*replyOut = reply;
				reply = NULL;
			}
		}
		if (reply != NULL) xpc_release(reply);
	}
	xpc_release(message);
	return status;
}

static void sendReleaseOf(CFStringRef name) {
	xpc_connection_t connection = clientConnection();
	if (connection == NULL) return;
	xpc_object_t message = messageCreate(CFPB_OP_RELEASE, name);
	xpc_connection_send_message(connection, message);
	xpc_release(message);
}

// The service asks for data or reports a new owner
static void clientRequest(xpc_connection_t connection, xpc_object_t message) {
	int64_t op = xpc_dictionary_get_int64(message, CFPB_KEY_OP);
	const char *nameUTF8 = xpc_dictionary_get_string(message, CFPB_KEY_NAME);
	if (nameUTF8 == NULL) return;
	CFStringRef name = createString(nameUTF8);
	if (name == NULL) return;

	if (op == CFPB_OP_PROVIDE) {
		const char *flavorUTF8 = xpc_dictionary_get_string(message, CFPB_KEY_FLAVOR);
		CFStringRef flavor = flavorUTF8 ? createString(flavorUTF8) : NULL;
		CFPasteboardItemID item = xpc_dictionary_get_uint64(message, CFPB_KEY_ITEM);
		xpc_retain(message);
		// the promise keeper is the application's: not on the queue of the connection, which it may block
		dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
			CFPasteboardStatus status = flavor ? entryProvide(name, item, flavor) : kCFPasteboardInvalid;
			xpc_object_t reply = xpc_dictionary_create_reply(message);
			if (reply != NULL) {
				xpc_dictionary_set_int64(reply, CFPB_KEY_STATUS, status);
				xpc_connection_send_message(connection, reply);
				xpc_release(reply);
			}
			xpc_release(message);
			if (flavor) CFRelease(flavor);
			CFRelease(name);
		});
		return;
	}
	if (op == CFPB_OP_OWNER_CHANGED) {
		dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
			entriesDrop(name, true);
			CFRelease(name);
		});
		return;
	}
	CFRelease(name);
}

static void clientEvent(xpc_connection_t connection, xpc_object_t event) {
	xpc_type_t type = xpc_get_type(event);
	if (type == XPC_TYPE_DICTIONARY) {
		clientRequest(connection, event);
	} else if (type == XPC_TYPE_ERROR) {
		// The service went away, and with it every pasteboard: the promises are void. (An invalid connection is not
		// used again; the next call makes a new one, which starts the service if needed.)
		if (event != XPC_ERROR_CONNECTION_INTERRUPTED) {
			pthread_mutex_lock(&gLock);
			if (gConnection == connection) gConnection = NULL;
			pthread_mutex_unlock(&gLock);
		}
		entriesDrop(NULL, false);
	}
}

// ---- the API ----

static CFPasteboardRef pasteboardMake(CFAllocatorRef allocator, CFStringRef name, Boolean ownsUnique) {
	CFPasteboardRef pb = (CFPasteboardRef)_CFRuntimeCreateInstance(allocator ? allocator : kCFAllocatorDefault, CFPasteboardGetTypeID(),
		sizeof(struct __CFPasteboard) - sizeof(CFRuntimeBase), NULL);
	if (pb == NULL) return NULL;
	pb->name = CFStringCreateCopy(kCFAllocatorDefault, name);
	pb->ownsUnique = ownsUnique;
	return pb;
}

CFPasteboardRef CFPasteboardCreate(CFAllocatorRef allocator, CFStringRef name) {
	char *utf8 = copyUTF8(name, CFPB_MAX_NAME_BYTES);
	if (utf8 == NULL) return NULL;
	free(utf8);
	return pasteboardMake(allocator, name, false);
}

CFPasteboardRef CFPasteboardCreateUnique(CFAllocatorRef allocator) {
	xpc_object_t reply;
	if (messageSend(messageCreate(CFPB_OP_CREATE_UNIQUE, NULL), &reply) != kCFPasteboardSuccess) {
		if (reply) xpc_release(reply);
		return NULL;
	}
	const char *name = xpc_dictionary_get_string(reply, CFPB_KEY_NAME);
	CFStringRef string = name ? createString(name) : NULL;
	CFPasteboardRef pb = string ? pasteboardMake(allocator, string, true) : NULL;
	if (string) CFRelease(string);
	xpc_release(reply);
	return pb;
}

CFStringRef CFPasteboardCopyName(CFPasteboardRef pb) {
	return CFStringCreateCopy(kCFAllocatorDefault, pb->name);
}

void CFPasteboardReleaseGlobally(CFPasteboardRef pb) {
	entriesDrop(pb->name, false);
	xpc_object_t reply;
	messageSend(messageCreate(CFPB_OP_RELEASE, pb->name), &reply);
	if (reply) xpc_release(reply);
	pb->ownsUnique = false;
}

// A request that has a status and nothing else to return
static CFPasteboardStatus statusOnly(xpc_object_t message) {
	xpc_object_t reply;
	CFPasteboardStatus status = messageSend(message, &reply);
	if (reply) xpc_release(reply);
	return status;
}

CFIndex CFPasteboardGetChangeCount(CFPasteboardRef pb) {
	xpc_object_t reply;
	if (messageSend(messageCreate(CFPB_OP_CHANGE_COUNT, pb->name), &reply) != kCFPasteboardSuccess) {
		if (reply) xpc_release(reply);
		return 0;
	}
	CFIndex count = (CFIndex)xpc_dictionary_get_int64(reply, CFPB_KEY_CHANGE);
	xpc_release(reply);
	return count;
}

CFIndex CFPasteboardBeginGeneration(CFPasteboardRef pb) {
	xpc_object_t reply;
	if (messageSend(messageCreate(CFPB_OP_BEGIN, pb->name), &reply) != kCFPasteboardSuccess) {
		if (reply) xpc_release(reply);
		return 0;
	}
	CFIndex count = (CFIndex)xpc_dictionary_get_int64(reply, CFPB_KEY_CHANGE);
	xpc_release(reply);
	entriesDrop(pb->name, false);   // the promises of the generation before
	return count;
}

CFPasteboardStatus CFPasteboardAddItem(CFPasteboardRef pb, CFPasteboardItemID *item) {
	xpc_object_t reply;
	CFPasteboardStatus status = messageSend(messageCreate(CFPB_OP_ADD_ITEM, pb->name), &reply);
	if (status == kCFPasteboardSuccess && item != NULL) *item = xpc_dictionary_get_uint64(reply, CFPB_KEY_ITEM);
	if (reply) xpc_release(reply);
	return status;
}

CFPasteboardStatus CFPasteboardGetItemCount(CFPasteboardRef pb, CFIndex *count) {
	xpc_object_t reply;
	CFPasteboardStatus status = messageSend(messageCreate(CFPB_OP_COUNT, pb->name), &reply);
	if (status == kCFPasteboardSuccess && count != NULL) *count = (CFIndex)xpc_dictionary_get_int64(reply, CFPB_KEY_CHANGE);
	if (reply) xpc_release(reply);
	return status;
}

CFPasteboardStatus CFPasteboardGetItemAtIndex(CFPasteboardRef pb, CFIndex index, CFPasteboardItemID *item) {
	if (index < 0) return kCFPasteboardBadIndex;
	xpc_object_t message = messageCreate(CFPB_OP_ITEM_AT, pb->name), reply;
	xpc_dictionary_set_int64(message, CFPB_KEY_INDEX, index);
	CFPasteboardStatus status = messageSend(message, &reply);
	if (status == kCFPasteboardSuccess && item != NULL) *item = xpc_dictionary_get_uint64(reply, CFPB_KEY_ITEM);
	if (reply) xpc_release(reply);
	return status;
}

// A request about a flavor of an item (flavor may be NULL for the item itself)
static xpc_object_t flavorMessage(int64_t op, CFPasteboardRef pb, CFPasteboardItemID item, CFStringRef flavor, Boolean *ok) {
	xpc_object_t message = messageCreate(op, pb->name);
	xpc_dictionary_set_uint64(message, CFPB_KEY_ITEM, item);
	*ok = true;
	if (flavor != NULL) {
		char *utf8 = copyUTF8(flavor, CFPB_MAX_NAME_BYTES);
		if (utf8 == NULL) *ok = false;
		else xpc_dictionary_set_string(message, CFPB_KEY_FLAVOR, utf8);
		free(utf8);
	}
	return message;
}

CFPasteboardStatus CFPasteboardCopyFlavorsForItem(CFPasteboardRef pb, CFPasteboardItemID item, CFArrayRef *flavors) {
	if (flavors == NULL) return kCFPasteboardInvalid;
	Boolean ok;
	xpc_object_t reply, message = flavorMessage(CFPB_OP_FLAVORS, pb, item, NULL, &ok);
	CFPasteboardStatus status = messageSend(message, &reply);
	if (status == kCFPasteboardSuccess) {
		xpc_object_t array = xpc_dictionary_get_value(reply, CFPB_KEY_FLAVORS);
		CFMutableArrayRef result = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
		size_t count = array && xpc_get_type(array) == XPC_TYPE_ARRAY ? xpc_array_get_count(array) : 0;
		for (size_t i = 0; i < count; i++) {
			const char *flavor = xpc_array_get_string(array, i);
			CFStringRef string = flavor ? createString(flavor) : NULL;
			if (string) {
				CFArrayAppendValue(result, string);
				CFRelease(string);
			}
		}
		*flavors = result;
	}
	if (reply) xpc_release(reply);
	return status;
}

CFPasteboardStatus CFPasteboardGetDataFlags(CFPasteboardRef pb, CFPasteboardItemID item, CFStringRef flavor, CFPasteboardFlavorFlags *flags) {
	Boolean ok;
	xpc_object_t reply, message = flavorMessage(CFPB_OP_FLAGS, pb, item, flavor, &ok);
	if (!ok) {
		xpc_release(message);
		return kCFPasteboardInvalid;
	}
	CFPasteboardStatus status = messageSend(message, &reply);
	if (status == kCFPasteboardSuccess && flags != NULL) *flags = (CFPasteboardFlavorFlags)xpc_dictionary_get_int64(reply, CFPB_KEY_FLAGS);
	if (reply) xpc_release(reply);
	return status;
}

Boolean CFPasteboardIsDataPromised(CFPasteboardRef pb, CFPasteboardItemID item, CFStringRef flavor) {
	Boolean ok;
	xpc_object_t reply, message = flavorMessage(CFPB_OP_FLAGS, pb, item, flavor, &ok);
	if (!ok) {
		xpc_release(message);
		return false;
	}
	Boolean promised = false;
	if (messageSend(message, &reply) == kCFPasteboardSuccess) promised = xpc_dictionary_get_bool(reply, CFPB_KEY_PROMISED);
	if (reply) xpc_release(reply);
	return promised;
}

CFPasteboardStatus CFPasteboardSetData(CFPasteboardRef pb, CFPasteboardItemID item, CFStringRef flavor, CFDataRef data, CFPasteboardFlavorFlags flags) {
	Boolean ok;
	xpc_object_t message = flavorMessage(CFPB_OP_SET, pb, item, flavor, &ok);
	if (!ok || (data != NULL && CFDataGetLength(data) > (CFIndex)CFPB_MAX_FLAVOR_BYTES)) {
		xpc_release(message);
		return ok ? kCFPasteboardTooLarge : kCFPasteboardInvalid;
	}
	xpc_dictionary_set_int64(message, CFPB_KEY_FLAGS, flags);
	if (data != NULL) {
		xpc_object_t bytes = xpc_data_create(CFDataGetBytePtr(data), (size_t)CFDataGetLength(data));
		xpc_dictionary_set_value(message, CFPB_KEY_DATA, bytes);
		xpc_release(bytes);
	}
	CFPasteboardStatus status = statusOnly(message);
	if (status == kCFPasteboardSuccess) {
		// the data keeps the promise, if there was one
		ProviderEntry *entry = entryClaim(pb->name, item, flavor);
		if (entry != NULL) providerEntryDestroy(entry);
	}
	return status;
}

CFPasteboardStatus CFPasteboardPromiseData(CFPasteboardRef pb, CFPasteboardItemID item, CFStringRef flavor, CFPasteboardFlavorFlags flags,
	const CFPasteboardProviderCallbacks *callbacks, void *info) {
	if (callbacks == NULL || callbacks->version != 0 || callbacks->provide == NULL) return kCFPasteboardInvalid;
	Boolean ok;
	xpc_object_t message = flavorMessage(CFPB_OP_PROMISE, pb, item, flavor, &ok);
	if (!ok) {
		xpc_release(message);
		return kCFPasteboardInvalid;
	}
	xpc_dictionary_set_int64(message, CFPB_KEY_FLAGS, flags);
	CFPasteboardStatus status = statusOnly(message);
	if (status != kCFPasteboardSuccess) return status;

	ProviderEntry *entry = calloc(1, sizeof(ProviderEntry));
	entry->pasteboard = (CFPasteboardRef)CFRetain(pb);
	entry->item = item;
	entry->flavor = CFStringCreateCopy(kCFAllocatorDefault, flavor);
	entry->callbacks = *callbacks;
	entry->info = info;
	ProviderEntry *replaced = entryClaim(pb->name, item, flavor);
	if (replaced != NULL) providerEntryDestroy(replaced);
	entryAdd(entry);
	return kCFPasteboardSuccess;
}

CFPasteboardStatus CFPasteboardCopyData(CFPasteboardRef pb, CFPasteboardItemID item, CFStringRef flavor, CFDataRef *data) {
	if (data == NULL) return kCFPasteboardInvalid;
	Boolean ok;
	// a promise of this process is kept by calling its owner directly; the service would call back into this process
	ProviderEntry *local = entryClaim(pb->name, item, flavor);
	if (local != NULL) {
		CFPasteboardStatus status = local->callbacks.provide(local->pasteboard, item, flavor, local->info);
		if (status != kCFPasteboardSuccess) {
			entryAdd(local);
			return status;
		}
		providerEntryDestroy(local);
	}
	xpc_object_t reply, message = flavorMessage(CFPB_OP_DATA, pb, item, flavor, &ok);
	if (!ok) {
		xpc_release(message);
		return kCFPasteboardInvalid;
	}
	CFPasteboardStatus status = messageSend(message, &reply);
	if (status == kCFPasteboardSuccess) {
		size_t length = 0;
		const void *bytes = xpc_dictionary_get_data(reply, CFPB_KEY_DATA, &length);
		if (bytes == NULL && length == 0 && xpc_dictionary_get_value(reply, CFPB_KEY_DATA) == NULL) status = kCFPasteboardInvalid;
		else *data = CFDataCreate(kCFAllocatorDefault, bytes, (CFIndex)length);
	}
	if (reply) xpc_release(reply);
	return status;
}

CFPasteboardStatus CFPasteboardResolveAllPromisedData(CFPasteboardRef pb) {
	CFIndex count = 0;
	CFPasteboardStatus result = CFPasteboardGetItemCount(pb, &count);
	for (CFIndex i = 0; result == kCFPasteboardSuccess && i < count; i++) {
		CFPasteboardItemID item;
		CFArrayRef flavors = NULL;
		if (CFPasteboardGetItemAtIndex(pb, i, &item) != kCFPasteboardSuccess || CFPasteboardCopyFlavorsForItem(pb, item, &flavors) != kCFPasteboardSuccess) {
			result = kCFPasteboardBadItem;
			break;
		}
		for (CFIndex f = 0; f < CFArrayGetCount(flavors); f++) {
			CFStringRef flavor = (CFStringRef)CFArrayGetValueAtIndex(flavors, f);
			if (!CFPasteboardIsDataPromised(pb, item, flavor)) continue;
			CFDataRef data = NULL;
			CFPasteboardStatus status = CFPasteboardCopyData(pb, item, flavor, &data);
			if (data) CFRelease(data);
			if (status != kCFPasteboardSuccess && result == kCFPasteboardSuccess) result = status;
		}
		CFRelease(flavors);
	}
	return result;
}

CFPasteboardStatus CFPasteboardCopyPasteLocation(CFPasteboardRef pb, CFURLRef *location) {
	if (location == NULL) return kCFPasteboardInvalid;
	*location = NULL;
	xpc_object_t reply;
	CFPasteboardStatus status = messageSend(messageCreate(CFPB_OP_COPY_LOCATION, pb->name), &reply);
	if (status == kCFPasteboardSuccess) {
		const char *utf8 = xpc_dictionary_get_string(reply, CFPB_KEY_LOCATION);
		CFStringRef string = utf8 ? createString(utf8) : NULL;
		if (string) {
			*location = CFURLCreateWithString(kCFAllocatorDefault, string, NULL);
			CFRelease(string);
		}
	}
	if (reply) xpc_release(reply);
	return status;
}

CFPasteboardStatus CFPasteboardSetPasteLocation(CFPasteboardRef pb, CFURLRef location) {
	xpc_object_t message = messageCreate(CFPB_OP_SET_LOCATION, pb->name);
	if (location != NULL) {
		char *utf8 = copyUTF8(CFURLGetString(location), CFPB_MAX_LOCATION_BYTES);
		if (utf8 == NULL) {
			xpc_release(message);
			return kCFPasteboardInvalid;
		}
		xpc_dictionary_set_string(message, CFPB_KEY_LOCATION, utf8);
		free(utf8);
	}
	return statusOnly(message);
}

/* ======================================================================== */
/* The service: what the pboard program runs                                 */
/* ======================================================================== */

// All of the service's state belongs to one serial queue; nothing in it blocks.

typedef struct Client {
	struct Client *next;
	xpc_connection_t connection;
	int uniqueBoards;
} Client;

// A reader that waits for a promised flavor
typedef struct Waiter {
	struct Waiter *next;
	xpc_object_t request;   // retained
} Waiter;

typedef struct Flavor {
	char *name;
	xpc_object_t data;      // NULL while promised
	size_t length;
	uint32_t flags;
	Boolean promised;
	Boolean visible;        // a promise reported with kCFPasteboardFlavorPromised
	Boolean providing;      // the owner has been asked
	Waiter *waiters;
} Flavor;

typedef struct Item {
	uint64_t id;
	Flavor *flavors;
	size_t count;
} Item;

typedef struct Board {
	struct Board *next;
	char *name;
	Boolean unique;
	Client *creator;        // of a unique board
	Client *owner;          // of the current generation
	uint64_t change;
	Item *items;
	size_t count;
	uint64_t nextItem;
	char *location;
	size_t bytes;
} Board;

// a request is dealt with after it, if it is answered later
#define DEFERRED INT64_MIN

static dispatch_queue_t sQueue;
static Client *sClients;
static Board *sBoards;
static size_t sBoardCount, sTotalBytes;

static Boolean isUniqueName(const char *name) {
	return strncmp(name, CFPB_UNIQUE_PREFIX, strlen(CFPB_UNIQUE_PREFIX)) == 0;
}

static Board *boardFind(const char *name, Client *client) {
	for (Board *b = sBoards; b != NULL; b = b->next) {
		if (strcmp(b->name, name) == 0) return (b->unique && b->creator != client) ? NULL : b;
	}
	return NULL;
}

static Item *itemFind(Board *b, uint64_t id) {
	for (size_t i = 0; i < b->count; i++) if (b->items[i].id == id) return &b->items[i];
	return NULL;
}

static Flavor *flavorFind(Item *item, const char *name) {
	for (size_t i = 0; i < item->count; i++) if (strcmp(item->flavors[i].name, name) == 0) return &item->flavors[i];
	return NULL;
}

// Answers the readers of a flavor: with its data if it has some, with the status if not
static void waitersFinish(Flavor *f, int64_t status) {
	Waiter *w = f->waiters;
	f->waiters = NULL;
	f->providing = false;
	while (w != NULL) {
		Waiter *next = w->next;
		xpc_object_t reply = xpc_dictionary_create_reply(w->request);
		xpc_connection_t to = xpc_dictionary_get_remote_connection(w->request);
		if (reply != NULL && to != NULL) {
			if (f->data != NULL) {
				xpc_dictionary_set_int64(reply, CFPB_KEY_STATUS, kCFPasteboardSuccess);
				xpc_dictionary_set_value(reply, CFPB_KEY_DATA, f->data);
			} else {
				xpc_dictionary_set_int64(reply, CFPB_KEY_STATUS, status);
			}
			xpc_connection_send_message(to, reply);
		}
		if (reply != NULL) xpc_release(reply);
		xpc_release(w->request);
		free(w);
		w = next;
	}
}

static void flavorFree(Board *b, Flavor *f) {
	waitersFinish(f, kCFPasteboardBadItem);
	if (f->data != NULL) {
		b->bytes -= f->length;
		sTotalBytes -= f->length;
		xpc_release(f->data);
	}
	free(f->name);
}

static void itemsClear(Board *b) {
	for (size_t i = 0; i < b->count; i++) {
		for (size_t j = 0; j < b->items[i].count; j++) flavorFree(b, &b->items[i].flavors[j]);
		free(b->items[i].flavors);
	}
	free(b->items);
	b->items = NULL;
	b->count = 0;
	b->nextItem = 1;
	free(b->location);
	b->location = NULL;
}

static void boardFree(Board *b) {
	for (Board **link = &sBoards; *link != NULL; link = &(*link)->next) {
		if (*link == b) {
			*link = b->next;
			break;
		}
	}
	itemsClear(b);
	if (b->unique && b->creator != NULL) b->creator->uniqueBoards--;
	sBoardCount--;
	free(b->name);
	free(b);
}

static Board *boardCreate(const char *name, Client *creator, Boolean unique) {
	if (sBoardCount >= CFPB_MAX_BOARDS) return NULL;
	Board *b = calloc(1, sizeof(Board));
	if (b == NULL) return NULL;
	b->name = strdup(name);
	b->unique = unique;
	b->creator = unique ? creator : NULL;
	b->nextItem = 1;
	b->next = sBoards;
	sBoards = b;
	sBoardCount++;
	if (unique) creator->uniqueBoards++;
	return b;
}

// the owner is gone: what it promised will not be kept
static void promisesDrop(Board *b) {
	for (size_t i = 0; i < b->count; i++) {
		Item *item = &b->items[i];
		for (size_t j = 0; j < item->count;) {
			if (item->flavors[j].promised) {
				flavorFree(b, &item->flavors[j]);
				memmove(&item->flavors[j], &item->flavors[j + 1], (item->count - j - 1) * sizeof(Flavor));
				item->count--;
			} else {
				j++;
			}
		}
	}
}

static void clientGone(Client *c) {
	Boolean known = false;
	for (Client *each = sClients; each != NULL; each = each->next) known |= each == c;
	if (!known) return;   // already gone
	for (Board *b = sBoards, *next; b != NULL; b = next) {
		next = b->next;
		if (b->unique && b->creator == c) {
			boardFree(b);
			continue;
		}
		if (b->owner == c) {
			b->owner = NULL;
			promisesDrop(b);
		}
	}
	for (Client **link = &sClients; *link != NULL; link = &(*link)->next) {
		if (*link == c) {
			*link = c->next;
			break;
		}
	}
	xpc_release(c->connection);
	free(c);
}

// ---- fields of a request, checked ----

static const char *getString(xpc_object_t m, const char *key) {
	xpc_object_t v = xpc_dictionary_get_value(m, key);
	if (v == NULL || xpc_get_type(v) != XPC_TYPE_STRING) return NULL;
	size_t length = xpc_string_get_length(v);
	return (length >= 1 && length <= CFPB_MAX_NAME_BYTES) ? xpc_string_get_string_ptr(v) : NULL;
}

static Boolean getInt(xpc_object_t m, const char *key, int64_t *out) {
	xpc_object_t v = xpc_dictionary_get_value(m, key);
	if (v == NULL || xpc_get_type(v) != XPC_TYPE_INT64) return false;
	*out = xpc_int64_get_value(v);
	return true;
}

static Boolean getUInt(xpc_object_t m, const char *key, uint64_t *out) {
	xpc_object_t v = xpc_dictionary_get_value(m, key);
	if (v == NULL || xpc_get_type(v) != XPC_TYPE_UINT64) return false;
	*out = xpc_uint64_get_value(v);
	return true;
}

// ---- asking the owner for a promised flavor ----

typedef struct Provide {
	char *board, *flavor;
	uint64_t item, change;
	Boolean done;
	int references;     // the answer and the timer
} Provide;

static void provideEnd(Provide *p, Boolean answered) {
	if (!p->done) {
		p->done = true;
		Board *b = NULL;
		for (b = sBoards; b != NULL; b = b->next) if (strcmp(b->name, p->board) == 0) break;
		Item *item = (b != NULL && b->change == p->change) ? itemFind(b, p->item) : NULL;
		Flavor *f = item ? flavorFind(item, p->flavor) : NULL;
		if (f != NULL && f->providing) waitersFinish(f, kCFPasteboardNoProvider);
	}
	if (--p->references == 0) {
		free(p->board);
		free(p->flavor);
		free(p);
	}
}

static void promiseRequest(Board *b, Item *item, Flavor *f, xpc_object_t request) {
	Waiter *w = calloc(1, sizeof(Waiter));
	if (w == NULL) return;
	xpc_retain(request);
	w->request = request;
	w->next = f->waiters;
	f->waiters = w;
	if (f->providing) return;
	f->providing = true;

	Provide *p = calloc(1, sizeof(Provide));
	p->board = strdup(b->name);
	p->flavor = strdup(f->name);
	p->item = item->id;
	p->change = b->change;
	p->references = 2;
	xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
	xpc_dictionary_set_int64(message, CFPB_KEY_OP, CFPB_OP_PROVIDE);
	xpc_dictionary_set_string(message, CFPB_KEY_NAME, b->name);
	xpc_dictionary_set_uint64(message, CFPB_KEY_ITEM, item->id);
	xpc_dictionary_set_string(message, CFPB_KEY_FLAVOR, f->name);
	xpc_connection_send_message_with_reply(b->owner->connection, message, sQueue, ^(xpc_object_t reply) { provideEnd(p, true); });
	xpc_release(message);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)CFPB_PROVIDE_TIMEOUT_SECONDS * NSEC_PER_SEC), sQueue, ^{ provideEnd(p, false); });
}

// ---- the operations ----

static int64_t opCreateUnique(Client *c, xpc_object_t reply) {
	if (c->uniqueBoards >= CFPB_MAX_UNIQUE_PER_CLIENT) return kCFPasteboardTooLarge;
	char name[CFPB_MAX_NAME_BYTES + 1];
	uint64_t random[2];
	arc4random_buf(random, sizeof(random));
	snprintf(name, sizeof(name), CFPB_UNIQUE_PREFIX "%016llx%016llx", (unsigned long long)random[0], (unsigned long long)random[1]);
	if (boardCreate(name, c, true) == NULL) return kCFPasteboardTooLarge;
	if (reply) xpc_dictionary_set_string(reply, CFPB_KEY_NAME, name);
	return kCFPasteboardSuccess;
}

static int64_t opBegin(Client *c, const char *name, xpc_object_t reply) {
	Board *b = boardFind(name, c);
	if (b == NULL) {
		if (isUniqueName(name)) return kCFPasteboardBadItem;   // unique boards come from CFPB_OP_CREATE_UNIQUE
		b = boardCreate(name, c, false);
		if (b == NULL) return kCFPasteboardTooLarge;
	}
	if (b->owner != NULL && b->owner != c) {
		xpc_object_t note = xpc_dictionary_create(NULL, NULL, 0);
		xpc_dictionary_set_int64(note, CFPB_KEY_OP, CFPB_OP_OWNER_CHANGED);
		xpc_dictionary_set_string(note, CFPB_KEY_NAME, name);
		xpc_connection_send_message(b->owner->connection, note);
		xpc_release(note);
	}
	itemsClear(b);
	b->owner = c;
	b->change++;
	if (reply) xpc_dictionary_set_int64(reply, CFPB_KEY_CHANGE, (int64_t)b->change);
	return kCFPasteboardSuccess;
}

static int64_t opAddItem(Client *c, Board *b, xpc_object_t reply) {
	if (b == NULL || b->owner != c) return kCFPasteboardNotOwner;
	if (b->count >= CFPB_MAX_ITEMS) return kCFPasteboardTooLarge;
	uint64_t id = b->nextItem;
	while (itemFind(b, id) != NULL) id++;
	Item *items = realloc(b->items, (b->count + 1) * sizeof(Item));
	if (items == NULL) return kCFPasteboardTooLarge;
	b->items = items;
	b->items[b->count++] = (Item){ id, NULL, 0 };
	b->nextItem = id + 1;
	if (reply) xpc_dictionary_set_uint64(reply, CFPB_KEY_ITEM_OUT, id);
	return kCFPasteboardSuccess;
}

// Puts data or a promise (data == NULL) on a flavor, making the item and the flavor if need be
static int64_t opPut(Client *c, Board *b, xpc_object_t m, Boolean promise) {
	if (b == NULL || b->owner != c) return kCFPasteboardNotOwner;
	uint64_t id;
	const char *flavorName = getString(m, CFPB_KEY_FLAVOR);
	int64_t flags;
	if (!getUInt(m, CFPB_KEY_ITEM, &id) || id == 0 || flavorName == NULL || !getInt(m, CFPB_KEY_FLAGS, &flags) || flags < 0 || flags > UINT32_MAX) {
		return kCFPasteboardInvalid;
	}
	xpc_object_t data = NULL;
	size_t length = 0;
	if (!promise) {
		data = xpc_dictionary_get_value(m, CFPB_KEY_DATA);
		if (data == NULL || xpc_get_type(data) != XPC_TYPE_DATA) return kCFPasteboardInvalid;
		length = xpc_data_get_length(data);
		if (length > CFPB_MAX_FLAVOR_BYTES) return kCFPasteboardTooLarge;
	}

	Item *item = itemFind(b, id);
	Flavor *f = item ? flavorFind(item, flavorName) : NULL;
	size_t before = (f != NULL && f->data != NULL) ? f->length : 0;
	if (item == NULL && b->count >= CFPB_MAX_ITEMS) return kCFPasteboardTooLarge;
	if (item != NULL && f == NULL && item->count >= CFPB_MAX_FLAVORS) return kCFPasteboardTooLarge;
	if (b->bytes - before + length > CFPB_MAX_BOARD_BYTES || sTotalBytes - before + length > CFPB_MAX_TOTAL_BYTES) return kCFPasteboardTooLarge;

	if (item == NULL) {
		Item *items = realloc(b->items, (b->count + 1) * sizeof(Item));
		if (items == NULL) return kCFPasteboardTooLarge;
		b->items = items;
		item = &b->items[b->count++];
		*item = (Item){ id, NULL, 0 };
		if (id >= b->nextItem) b->nextItem = id + 1;
	}
	if (f == NULL) {
		Flavor *flavors = realloc(item->flavors, (item->count + 1) * sizeof(Flavor));
		char *copy = strdup(flavorName);
		if (flavors == NULL || copy == NULL) {
			free(copy);
			if (flavors != NULL) item->flavors = flavors;
			return kCFPasteboardTooLarge;
		}
		item->flavors = flavors;
		f = &flavors[item->count++];
		memset(f, 0, sizeof(*f));
		f->name = copy;
	}
	if (f->data != NULL) {
		b->bytes -= f->length;
		sTotalBytes -= f->length;
		xpc_release(f->data);
		f->data = NULL;
		f->length = 0;
	}
	f->flags = (uint32_t)flags & ~(uint32_t)(kCFPasteboardFlavorPromised | kCFPasteboardFlavorPromiseVisible);
	if (promise) {
		f->promised = true;
		f->visible = (flags & kCFPasteboardFlavorPromiseVisible) != 0;
	} else {
		xpc_retain(data);
		f->data = data;
		f->length = length;
		b->bytes += length;
		sTotalBytes += length;
		f->promised = false;
		f->visible = false;
		waitersFinish(f, kCFPasteboardSuccess);   // the readers that wait for this flavor
	}
	return kCFPasteboardSuccess;
}

static int64_t opItemFlavor(Board *b, int64_t op, xpc_object_t m, xpc_object_t reply) {
	uint64_t id;
	if (!getUInt(m, CFPB_KEY_ITEM, &id) || id == 0) return kCFPasteboardInvalid;
	Item *item = b ? itemFind(b, id) : NULL;
	if (item == NULL) return kCFPasteboardBadItem;
	if (op == CFPB_OP_FLAVORS) {
		xpc_object_t array = xpc_array_create(NULL, 0);
		for (size_t i = 0; i < item->count; i++) xpc_array_set_string(array, XPC_ARRAY_APPEND, item->flavors[i].name);
		if (reply) xpc_dictionary_set_value(reply, CFPB_KEY_FLAVORS, array);
		xpc_release(array);
		return kCFPasteboardSuccess;
	}
	const char *flavorName = getString(m, CFPB_KEY_FLAVOR);
	if (flavorName == NULL) return kCFPasteboardInvalid;
	Flavor *f = flavorFind(item, flavorName);
	if (f == NULL) return kCFPasteboardBadFlavor;
	if (op == CFPB_OP_FLAGS) {
		if (reply) {
			xpc_dictionary_set_int64(reply, CFPB_KEY_FLAGS, f->flags | ((f->promised && f->visible) ? kCFPasteboardFlavorPromised : 0));
			xpc_dictionary_set_bool(reply, CFPB_KEY_PROMISED, f->promised);
		}
		return kCFPasteboardSuccess;
	}
	// CFPB_OP_DATA
	if (!f->promised) {
		if (reply) xpc_dictionary_set_value(reply, CFPB_KEY_DATA, f->data);
		return kCFPasteboardSuccess;
	}
	if (b->owner == NULL) return kCFPasteboardNoProvider;
	promiseRequest(b, item, f, m);
	return DEFERRED;
}

static int64_t serve(Client *c, xpc_object_t m, xpc_object_t reply) {
	int64_t op;
	if (!getInt(m, CFPB_KEY_OP, &op)) return kCFPasteboardInvalid;
	if (op == CFPB_OP_CREATE_UNIQUE) return opCreateUnique(c, reply);
	const char *name = getString(m, CFPB_KEY_NAME);
	if (name == NULL) return kCFPasteboardInvalid;
	if (op == CFPB_OP_BEGIN) return opBegin(c, name, reply);

	Board *b = boardFind(name, c);
	switch (op) {
	case CFPB_OP_CHANGE_COUNT:
		if (reply) xpc_dictionary_set_int64(reply, CFPB_KEY_CHANGE, b ? (int64_t)b->change : 0);
		return kCFPasteboardSuccess;
	case CFPB_OP_COUNT:
		if (reply) xpc_dictionary_set_int64(reply, CFPB_KEY_CHANGE, b ? (int64_t)b->count : 0);
		return kCFPasteboardSuccess;
	case CFPB_OP_ITEM_AT: {
		int64_t index;
		if (!getInt(m, CFPB_KEY_INDEX, &index)) return kCFPasteboardInvalid;
		if (b == NULL || index < 0 || (uint64_t)index >= b->count) return kCFPasteboardBadIndex;
		if (reply) xpc_dictionary_set_uint64(reply, CFPB_KEY_ITEM_OUT, b->items[index].id);
		return kCFPasteboardSuccess;
	}
	case CFPB_OP_ADD_ITEM:
		return opAddItem(c, b, reply);
	case CFPB_OP_FLAVORS:
	case CFPB_OP_FLAGS:
	case CFPB_OP_DATA:
		return opItemFlavor(b, op, m, reply);
	case CFPB_OP_SET:
		return opPut(c, b, m, false);
	case CFPB_OP_PROMISE:
		return opPut(c, b, m, true);
	case CFPB_OP_SET_LOCATION: {
		if (b == NULL || b->owner != c) return kCFPasteboardNotOwner;
		xpc_object_t v = xpc_dictionary_get_value(m, CFPB_KEY_LOCATION);
		char *location = NULL;
		if (v != NULL) {
			if (xpc_get_type(v) != XPC_TYPE_STRING || xpc_string_get_length(v) == 0 || xpc_string_get_length(v) > CFPB_MAX_LOCATION_BYTES) return kCFPasteboardInvalid;
			location = strdup(xpc_string_get_string_ptr(v));
		}
		free(b->location);
		b->location = location;
		return kCFPasteboardSuccess;
	}
	case CFPB_OP_COPY_LOCATION:
		if (reply && b != NULL && b->location != NULL) xpc_dictionary_set_string(reply, CFPB_KEY_LOCATION, b->location);
		return kCFPasteboardSuccess;
	case CFPB_OP_RELEASE:
		if (b != NULL && b->unique) boardFree(b);
		return kCFPasteboardSuccess;
	default:
		return kCFPasteboardInvalid;
	}
}

static void clientMessage(Client *c, xpc_object_t m) {
	xpc_object_t reply = xpc_dictionary_create_reply(m);   // NULL if the sender wants no answer
	int64_t status = serve(c, m, reply);
	if (reply != NULL) {
		if (status != DEFERRED) {
			xpc_dictionary_set_int64(reply, CFPB_KEY_STATUS, status);
			xpc_connection_send_message(c->connection, reply);
		}
		xpc_release(reply);
	}
}

static void clientNew(xpc_connection_t connection) {
	Client *c = calloc(1, sizeof(Client));
	if (c == NULL) {
		xpc_connection_cancel(connection);
		return;
	}
	xpc_retain(connection);
	c->connection = connection;
	c->next = sClients;
	sClients = c;
	xpc_connection_set_target_queue(connection, sQueue);
	xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
		xpc_type_t type = xpc_get_type(event);
		if (type == XPC_TYPE_DICTIONARY) {
			clientMessage(c, event);
		} else if (type == XPC_TYPE_ERROR) {
			if (event == XPC_ERROR_CONNECTION_INVALID || event == XPC_ERROR_CONNECTION_INTERRUPTED) clientGone(c);
		}
	});
	xpc_connection_resume(connection);
}

void __CFPasteboardRunService(void) {
	sQueue = dispatch_queue_create("com.apple.pasteboard.service", NULL);
	xpc_connection_t listener = xpc_connection_create_mach_service(CFPB_SERVICE_NAME, sQueue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
	if (listener == NULL) {
		fprintf(stderr, "pboard: cannot serve " CFPB_SERVICE_NAME "\n");
		exit(1);
	}
	xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
		if (xpc_get_type(event) == XPC_TYPE_CONNECTION) clientNew(event);
	});
	xpc_connection_resume(listener);
	dispatch_main();
}
