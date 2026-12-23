/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A game's exe -> its Steam app id, for non-Steam copies (GOG, Epic, games added by hand, Steam shortcuts): such a copy has no
 * SteamAppId (or a shortcut's id >= 2^31), so presets_builtin.inc's rows never matched it. server_presets.c reads the exe from the
 * process's own command line (/proc/<pid>/cmdline: Wine shows the Windows path, 'S:\...\LOP-Win64-Shipping.exe'), matches it here
 * case-insensitively, and the app id's built-in rows and <cache dir>/presets/<appid>.env then apply as for the Steam copy.
 *
 *   {"<exe>", "<appid>"},
 *
 * Only exe names seen in our own logs beside that app id ('process N is <exe>@steam<appid>', or a cmdline read), and only
 * distinctive names: never game.exe / launcher.exe / start.exe and the like (presets_table_test checks: deny list, one app id per exe).
 */
{"re2.exe", "883710"},                 /* 're2.exe@steam883710' */
{"re3.exe", "952060"},                 /* 're3.exe@steam952060' x12 */
{"re8.exe", "1196590"},                /* 're8.exe@steam1196590' x19 */
{"eldenring.exe", "1245620"},          /* 'eldenring.exe@steam1245620' x7 */
{"LOP-Win64-Shipping.exe", "1627720"}, /* G925 tablet cmdline 11-24 'S:\steamapps\common\Lies of P\...\LOP-Win64-Shipping.exe LiesofP' */
{"ForzaHorizon4.exe", "1293830"},      /* a player log 11-30: 'process 4030 is ForzaHorizon4.e@steam17577065676508495872' (a shortcut) */
