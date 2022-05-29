#!/usr/bin/python3
## @file
#  Dump Bootlog files
#
#  Copyright (c) 2022, Amazon Development Center Germany GmbH. All rights reserved.<BR>
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#

from __future__ import print_function

VersionNumber = '0.1'
__copyright__ = "Copyright (c) 2022, Amazon Development Center Germany GmbH. All rights reserved.."

import argparse
import os
import sys
import struct
import uuid

class Fbpt:
    """Parses an Fbpt and provides a string representation
    """

    def __init__(self, log):
        self.entries = []
        off = 0

        record_type, record_length, revision, = struct.unpack_from('<HBB', log)
        if record_type != 0x2:
            raise Exception("Fbpt starts with an FBPT Data Record. Expected 0x2. Found %s." % record_type)
        if record_length != 48:
            raise Exception("Fbpt starts with an FBPT Data Record. (%d != 48)." % (record_length, lastbyte))

        while off < len(log):
            record_type, record_length, revision, = struct.unpack_from('<HBB', log, off)
            if record_type == 0 or record_length == 0:
                break

            if record_type == 0x2: # Firmware Basic Boot Performance Record
                record_type, record_length, revision, reserved, reset_end, loadimage, startimage, ebs_start, ebs_end = struct.unpack_from('<HBBLQQQQQ', log)
                self.entries.append({ "time": loadimage / 1000000000.,
                                      "msg": "LoadImage()"})
                self.entries.append({ "time": startimage / 1000000000.,
                                      "msg": "StartImage()"})
                self.entries.append({ "time": ebs_start / 1000000000.,
                                      "msg": "ExitBootServices() Start"})
                self.entries.append({ "time": ebs_end / 1000000000.,
                                      "msg": "ExitBootServices() End"})
            elif record_type == 0x1010: # FPDT_GUID_EVENT_TYPE
                record_type, record_length, revision, progress_id, apic_id, timestamp, guid = struct.unpack_from('<HBBHLQ16s', log, off)
                self.entries.append({ "time": timestamp / 1000000000.,
                                      "guid": guid,
                                      "msg": "GUID Event"})
            elif record_type == 0x1011: # FPDT_DYNAMIC_STRING_EVENT_TYPE
                record_type, record_length, revision, progress_id, apic_id, timestamp, guid, string = struct.unpack_from('<HBBHLQ16s%ds' % (record_length - 34), log, off)
                self.entries.append({ "time": timestamp / 1000000000.,
                                      "guid": guid,
                                      "msg": "String Event: %s" % string.decode("utf-8").rstrip('\0')})
            elif record_type == 0x1012: # FPDT_DUAL_GUID_STRING_EVENT_TYPE
                record_type, record_length, revision, progress_id, apic_id, timestamp, guid, guid2, string = struct.unpack_from('<HBBHLQ16s16s%ds' % (record_length - 50), log, off)
                self.entries.append({ "time": timestamp / 1000000000.,
                                      "guid": guid,
                                      "msg": "Guid-String Event: guid2=%s %s" % (guid2, string)})
            elif record_type == 0x1013: # FPDT_GUID_QWORD_EVENT_TYPE
                record_type, record_length, revision, progress_id, apic_id, timestamp, guid, qw = struct.unpack_from('<HBBHLQ16sQ', log, off)
                self.entries.append({ "time": timestamp / 1000000000.,
                                      "guid": guid,
                                      "msg": "QW Event: qw=0x%x" % (qw)})
            elif record_type == 0x1014: # FPDT_GUID_QWORD_STRING_EVENT_TYPE
                record_type, record_length, revision, progress_id, apic_id, timestamp, guid, qw, string = struct.unpack_from('<HBBHLQ16sQ%ds' % ((record_length - 42)), log, off)
                self.entries.append({ "time": timestamp / 1000000000.,
                                      "guid": guid,
                                      "msg": "QW-String Event: qw=0x%x %s" % (qw, string.decode("utf-8").rstrip('\0'))})

            off = off + record_length

    def __str__(self):
        fmt = "[%14.6f] %s"
        r = ""
        for entry in self.entries:
            if 'guid' in entry:
                r = r + "[%14.6f] [%s] %s" % (entry["time"], uuid.UUID(bytes_le=entry["guid"]), entry["msg"]) + '\n'
            else:
                r = r + "[%14.6f] %s" % (entry["time"], entry["msg"]) + '\n'

        return r

class DebugLog:
    """Parses a Bootlog blob and provides a string representation
    """

    def __init__(self, log):
        self.entries = []
        off = 0

        signature, self.producer, extraheadertype, extraheadersize, msgextraheadersize, lastbyte, self.tickspersecond = struct.unpack_from('<4s4sHBBLQ', log)
        if signature != b'BTLH':
            raise Exception("File has incorrect signature. Expected b'BTLH'. Found %s." % signature)
        if len(log) < lastbyte:
            raise Exception("File smaller than total log contents (%d < %d). It was probably truncated." % (len(log), lastbyte))
        off = 4 + 4 + 2 + 1 + 1 + 4 + 8 + extraheadersize

        while off < lastbyte:
            off = off + msgextraheadersize
            time, = struct.unpack_from('<Q', log, off)
            off = off + 8
            msg = log[off:log.find(b'\0', off)]
            off = off + len(msg) + 1
            if self.tickspersecond != 0:
                time = time / float(self.tickspersecond)
            self.entries.append({ "time": time,
                                  "msg": msg.decode("utf-8")})

    def __str__(self):
        if self.tickspersecond != 0:
           fmt = "[%14.6f] %s"
        else:
           fmt = "[%14s] %s"
        r = ""
        newline = True
        for entry in self.entries:
          if newline:
              r = r + fmt % (entry["time"], entry["msg"])
          else:
              r = r + "%s" % (entry["msg"])

          try:
              if entry["msg"][-1] == '\n':
                  newline = True
              else:
                  newline = False
          except:
              pass

        return r

class DumpDebugLogApp:
    """Dumps Configuration Table based Debug Logs."""

    def __init__(self):
        self.parse_options()

        for source in self.args.source:
            log = open(source, mode='rb').read()
            try:
                print(DebugLog(log))
            except:
                print(Fbpt(log))

    def parse_options(self):
        parser = argparse.ArgumentParser(description=__copyright__)
        parser.add_argument('--version', action='version',
                            version='%(prog)s ' + VersionNumber)
        parser.add_argument('source', nargs='+',
                            help='[Debug Log Configuration Table]')
        self.args = parser.parse_args()

if __name__ == "__main__":
    DumpDebugLogApp()
