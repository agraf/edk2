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
            print(DebugLog(log))

    def parse_options(self):
        parser = argparse.ArgumentParser(description=__copyright__)
        parser.add_argument('--version', action='version',
                            version='%(prog)s ' + VersionNumber)
        parser.add_argument('source', nargs='+',
                            help='[Debug Log Configuration Table]')
        self.args = parser.parse_args()

if __name__ == "__main__":
    DumpDebugLogApp()
