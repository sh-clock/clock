#!/usr/bin/env python3
"""Patch: wire ui_calendar_refresh after ROWS_BATCH lands in bus_client.c."""
import re

path = "main/bus_client.c"
src = open(path).read()
old = """    case BUS_T_ROWS_BATCH:
        rows_batch_apply(f->body, f->len);
        break;"""
new = """    case BUS_T_ROWS_BATCH:
        rows_batch_apply(f->body, f->len);
        /* Calendar view refreshes from the row cache (its contract:
         * "called after a ROWS_BATCH lands"). */
        {
            extern void ui_calendar_refresh(void);
            ui_calendar_refresh();
        }
        break;"""
assert old in src, "pattern not found"
src = src.replace(old, new)
open(path, "w").write(src)
print("calendar refresh wired")
