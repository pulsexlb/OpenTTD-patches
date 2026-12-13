/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 */

/** @file train_prefetch.h Cache hints for repeated accesses during a train tick. */

#ifndef TRAIN_PREFETCH_H
#define TRAIN_PREFETCH_H

#include INCLUDE_FOR_PREFETCH_NTA

/** Keep the line available for the following movement and per-vehicle passes. */
inline void PrefetchTrainField([[maybe_unused]] const void *address)
{
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
	_mm_prefetch(static_cast<const char *>(address), _MM_HINT_T0);
#elif defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(address, 0, 3);
#endif
}

#endif /* TRAIN_PREFETCH_H */
