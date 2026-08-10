{
  "patcher": {
    "fileversion": 1,
    "appversion": {
      "major": 9,
      "minor": 1,
      "revision": 2,
      "architecture": "x64",
      "modernui": 1
    },
    "classnamespace": "box",
    "rect": [
      80.0,
      80.0,
      900.0,
      560.0
    ],
    "boxes": [
      {
        "box": {
          "maxclass": "comment",
          "patching_rect": [
            30.0,
            20.0,
            520.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 0,
          "id": "cTitle",
          "text": "jit.airplay.send~  --  send Jitter video + MC audio to an Apple TV",
          "fontsize": 13.0
        }
      },
      {
        "box": {
          "maxclass": "comment",
          "patching_rect": [
            30.0,
            44.0,
            760.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 0,
          "id": "cSteps",
          "text": "1) discover   2) pick a receiver from the umenu   3) connect   4) pair, read the code off the TV, then 'pin <code>'   5) start"
        }
      },
      {
        "box": {
          "maxclass": "comment",
          "patching_rect": [
            30.0,
            66.0,
            500.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 0,
          "id": "cSteps2",
          "text": "Pairing is only needed once per receiver - credentials are saved."
        }
      },
      {
        "box": {
          "maxclass": "message",
          "patching_rect": [
            30.0,
            110.0,
            62.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 1,
          "id": "mDiscover",
          "text": "discover",
          "outlettype": [
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "umenu",
          "patching_rect": [
            30.0,
            145.0,
            220.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 3,
          "id": "uDevices",
          "outlettype": [
            "int",
            "",
            ""
          ],
          "items": [],
          "types": []
        }
      },
      {
        "box": {
          "maxclass": "message",
          "patching_rect": [
            30.0,
            185.0,
            58.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 1,
          "id": "mConnect",
          "text": "connect",
          "outlettype": [
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "message",
          "patching_rect": [
            30.0,
            220.0,
            38.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 1,
          "id": "mPair",
          "text": "pair",
          "outlettype": [
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "comment",
          "patching_rect": [
            110.0,
            258.0,
            230.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 0,
          "id": "cPin",
          "text": "type the 4-digit code from the TV:"
        }
      },
      {
        "box": {
          "maxclass": "number",
          "patching_rect": [
            30.0,
            255.0,
            60.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 2,
          "id": "nPin",
          "outlettype": [
            "",
            "bang"
          ]
        }
      },
      {
        "box": {
          "maxclass": "message",
          "patching_rect": [
            30.0,
            290.0,
            52.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 1,
          "id": "mPin",
          "text": "pin $1",
          "outlettype": [
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "message",
          "patching_rect": [
            30.0,
            330.0,
            40.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 1,
          "id": "mStart",
          "text": "start",
          "outlettype": [
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "message",
          "patching_rect": [
            80.0,
            330.0,
            37.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 1,
          "id": "mStop",
          "text": "stop",
          "outlettype": [
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "message",
          "patching_rect": [
            130.0,
            330.0,
            48.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 1,
          "id": "mForget",
          "text": "forget",
          "outlettype": [
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "comment",
          "patching_rect": [
            300.0,
            110.0,
            300.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 0,
          "id": "cVid",
          "text": "video source (even dims required for H.264)"
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            300.0,
            145.0,
            70.0,
            22.0
          ],
          "numinlets": 2,
          "numoutlets": 1,
          "id": "oMetro",
          "text": "qmetro 33",
          "outlettype": [
            "bang"
          ]
        }
      },
      {
        "box": {
          "maxclass": "toggle",
          "patching_rect": [
            300.0,
            110.0,
            24.0,
            24.0
          ],
          "numinlets": 1,
          "numoutlets": 1,
          "id": "tGo",
          "outlettype": [
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            300.0,
            180.0,
            330.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 2,
          "id": "oBfg",
          "text": "jit.bfg @dim 1280 720 @basis sinusoid @planemap 0 1 2 3",
          "outlettype": [
            "jit_matrix",
            "bang"
          ]
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            300.0,
            215.0,
            165.0,
            22.0
          ],
          "numinlets": 2,
          "numoutlets": 2,
          "id": "oMatrix",
          "text": "jit.matrix 4 char 1280 720",
          "outlettype": [
            "jit_matrix",
            "bang"
          ]
        }
      },
      {
        "box": {
          "maxclass": "jit.pwindow",
          "patching_rect": [
            300.0,
            255.0,
            200.0,
            120.0
          ],
          "numinlets": 2,
          "numoutlets": 2,
          "id": "pwPreview",
          "outlettype": [
            "",
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "comment",
          "patching_rect": [
            560.0,
            110.0,
            120.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 0,
          "id": "cAud",
          "text": "audio source"
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            560.0,
            145.0,
            95.0,
            22.0
          ],
          "numinlets": 2,
          "numoutlets": 1,
          "id": "oTone",
          "text": "mc.cycle~ 220",
          "outlettype": [
            "multichannelsignal"
          ]
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            560.0,
            180.0,
            115.0,
            22.0
          ],
          "numinlets": 2,
          "numoutlets": 2,
          "id": "oGain",
          "text": "mc.gain~ @chans 2",
          "outlettype": [
            "multichannelsignal",
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            30.0,
            400.0,
            300.0,
            22.0
          ],
          "numinlets": 2,
          "numoutlets": 2,
          "id": "oSend",
          "text": "jit.airplay.send~ @fps 30 @bitrate 8000 @audio 1",
          "outlettype": [
            "",
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            30.0,
            470.0,
            135.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 0,
          "id": "oPrint",
          "text": "print airplay @popup 0"
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            190.0,
            440.0,
            265.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 5,
          "id": "oRoute",
          "text": "route status pin_required paired streaming",
          "outlettype": [
            "",
            "",
            "",
            "",
            ""
          ]
        }
      },
      {
        "box": {
          "maxclass": "newobj",
          "patching_rect": [
            190.0,
            480.0,
            120.0,
            22.0
          ],
          "numinlets": 1,
          "numoutlets": 0,
          "id": "oPrintState",
          "text": "print state @popup 0"
        }
      }
    ],
    "lines": [
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "mDiscover",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "uDevices",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "mConnect",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "mPair",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "mPin",
            0
          ],
          "source": [
            "nPin",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "mPin",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "mStart",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "mStop",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "mForget",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oMetro",
            0
          ],
          "source": [
            "tGo",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oBfg",
            0
          ],
          "source": [
            "oMetro",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oMatrix",
            0
          ],
          "source": [
            "oBfg",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "pwPreview",
            0
          ],
          "source": [
            "oMatrix",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            0
          ],
          "source": [
            "oMatrix",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oGain",
            0
          ],
          "source": [
            "oTone",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oSend",
            1
          ],
          "source": [
            "oGain",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "uDevices",
            0
          ],
          "source": [
            "oSend",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oRoute",
            0
          ],
          "source": [
            "oSend",
            1
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oPrint",
            0
          ],
          "source": [
            "oRoute",
            0
          ]
        }
      },
      {
        "patchline": {
          "destination": [
            "oPrintState",
            0
          ],
          "source": [
            "oRoute",
            4
          ]
        }
      }
    ]
  }
}