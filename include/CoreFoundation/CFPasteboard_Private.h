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

/* CFPasteboard_Private.h

   The pasteboard service: the program that keeps the pasteboards of the container (see CFPasteboard.h).
*/

#ifndef __COREFOUNDATION_CFPASTEBOARD_PRIVATE__
#define __COREFOUNDATION_CFPASTEBOARD_PRIVATE__ 1

#include <CoreFoundation/CFPasteboard.h>

CF_EXTERN_C_BEGIN

/* Serves the Mach service com.apple.pasteboard.1 and never returns. It is meant to be the whole of the pboard program,
   which launchd starts on the first lookup of the service. */
CF_EXPORT void __CFPasteboardRunService(void) __attribute__((noreturn));

CF_EXTERN_C_END

#endif /* __COREFOUNDATION_CFPASTEBOARD_PRIVATE__ */
