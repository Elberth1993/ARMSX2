// SPDX-FileCopyrightText: 2026 RX6H
// SPDX-License-Identifier: GPL-3.0+

#pragma once

// RX6H: medidor por amostragem das threads do emulador (ver Rx6hProf.cpp).
namespace Rx6hProf
{
	void ThreadStart(const char* name);
	void ThreadStop();
} // namespace Rx6hProf
