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
        "rect": [ 1519.0, 339.0, 900.0, 560.0 ],
        "boxes": [
            {
                "box": {
                    "id": "obj-1",
                    "maxclass": "newobj",
                    "numinlets": 1,
                    "numoutlets": 2,
                    "outlettype": [ "jit_gl_texture", "" ],
                    "patching_rect": [ 226.0, 352.0, 70.0, 22.0 ],
                    "text": "jit.gl.texture"
                }
            },
            {
                "box": {
                    "data": {
                        "clips": [
                            {
                                "absolutepath": "dust.mp4",
                                "filename": "dust.mp4",
                                "filekind": "moviefile",
                                "id": "u010002164",
                                "loop": 1,
                                "content_state": {
                                    "loop": 1
                                }
                            }
                        ]
                    },
                    "drawto": "",
                    "id": "obj-4",
                    "loop": 1,
                    "maxclass": "jit.playlist",
                    "numinlets": 1,
                    "numoutlets": 3,
                    "outlettype": [ "jit_matrix", "", "dictionary" ],
                    "output_texture": 0,
                    "parameter_enable": 0,
                    "patching_rect": [ 300.0, 284.0, 150.0, 30.0 ],
                    "saved_attribute_attributes": {
                        "candicane2": {
                            "expression": ""
                        },
                        "candicane3": {
                            "expression": ""
                        },
                        "candicane4": {
                            "expression": ""
                        },
                        "candicane5": {
                            "expression": ""
                        },
                        "candicane6": {
                            "expression": ""
                        },
                        "candicane7": {
                            "expression": ""
                        },
                        "candicane8": {
                            "expression": ""
                        }
                    }
                }
            },
            {
                "box": {
                    "fontsize": 13.0,
                    "id": "cT",
                    "maxclass": "comment",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 30.0, 20.0, 520.0, 21.0 ],
                    "text": "jit.airplay.send~  --  send Jitter video + MC audio to an Apple TV"
                }
            },
            {
                "box": {
                    "id": "cS",
                    "maxclass": "comment",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 30.0, 44.0, 760.0, 20.0 ],
                    "text": "1) discover  2) pick receiver  3) connect  4) if asked: pair, read code off TV, then 'pin <code>'  5) start"
                }
            },
            {
                "box": {
                    "id": "cS2",
                    "maxclass": "comment",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 30.0, 66.0, 560.0, 20.0 ],
                    "text": "Pairing is once per receiver - credentials are saved to the package support folder."
                }
            },
            {
                "box": {
                    "id": "mDisc",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 30.0, 110.0, 62.0, 22.0 ],
                    "text": "discover"
                }
            },
            {
                "box": {
                    "id": "uDev",
                    "items": [ "c’s MacBook Pro (MacBookPro18,4)", ",", "Bedroom (3) (AppleTV6,2)", ",", "Living Room TV (AppleTV6,2)" ],
                    "maxclass": "umenu",
                    "numinlets": 1,
                    "numoutlets": 3,
                    "outlettype": [ "int", "", "" ],
                    "parameter_enable": 0,
                    "patching_rect": [ 85.0, 145.0, 240.0, 22.0 ]
                }
            },
            {
                "box": {
                    "id": "mConn",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 30.0, 185.0, 58.0, 22.0 ],
                    "text": "connect"
                }
            },
            {
                "box": {
                    "id": "mPair",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 100.0, 185.0, 38.0, 22.0 ],
                    "text": "pair"
                }
            },
            {
                "box": {
                    "id": "mForget",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 150.0, 185.0, 48.0, 22.0 ],
                    "text": "forget"
                }
            },
            {
                "box": {
                    "id": "cPin",
                    "maxclass": "comment",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 100.0, 223.0, 300.0, 20.0 ],
                    "text": "4-digit code from the TV (only on first pairing):"
                }
            },
            {
                "box": {
                    "id": "nPin",
                    "maxclass": "number",
                    "numinlets": 1,
                    "numoutlets": 2,
                    "outlettype": [ "", "bang" ],
                    "parameter_enable": 0,
                    "patching_rect": [ 30.0, 220.0, 60.0, 22.0 ]
                }
            },
            {
                "box": {
                    "id": "mPin",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 30.0, 255.0, 52.0, 22.0 ],
                    "text": "pin $1"
                }
            },
            {
                "box": {
                    "id": "mStart",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 30.0, 295.0, 40.0, 22.0 ],
                    "text": "start"
                }
            },
            {
                "box": {
                    "id": "mStop",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 80.0, 295.0, 37.0, 22.0 ],
                    "text": "stop"
                }
            },
            {
                "box": {
                    "id": "mPerf",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 140.0, 295.0, 85.0, 22.0 ],
                    "text": "perfstats $1"
                }
            },
            {
                "box": {
                    "id": "tPerf",
                    "maxclass": "toggle",
                    "numinlets": 1,
                    "numoutlets": 1,
                    "outlettype": [ "int" ],
                    "parameter_enable": 0,
                    "patching_rect": [ 140.0, 265.0, 24.0, 24.0 ]
                }
            },
            {
                "box": {
                    "id": "cPerf",
                    "maxclass": "comment",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 170.0, 266.0, 70.0, 20.0 ],
                    "text": "perfstats"
                }
            },
            {
                "box": {
                    "id": "cVid",
                    "maxclass": "comment",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 320.0, 110.0, 470.0, 20.0 ],
                    "text": "video source - click 'read' and choose a movie (needs 4-plane char, even dims)"
                }
            },
            {
                "box": {
                    "id": "cAud",
                    "maxclass": "comment",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 560.0, 110.0, 220.0, 20.0 ],
                    "text": "audio source (turn on the DAC)"
                }
            },
            {
                "box": {
                    "id": "oTone",
                    "maxclass": "newobj",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "multichannelsignal" ],
                    "patching_rect": [ 560.0, 145.0, 95.0, 22.0 ],
                    "text": "mc.cycle~ 220"
                }
            },
            {
                "box": {
                    "id": "oGain",
                    "maxclass": "gain~",
                    "multichannelvariant": 1,
                    "numinlets": 1,
                    "numoutlets": 2,
                    "outlettype": [ "multichannelsignal", "" ],
                    "parameter_enable": 0,
                    "patching_rect": [ 560.0, 180.0, 22.0, 140.0 ]
                }
            },
            {
                "box": {
                    "id": "oSend",
                    "maxclass": "newobj",
                    "numinlets": 2,
                    "numoutlets": 2,
                    "outlettype": [ "", "" ],
                    "patching_rect": [ 30.0, 400.0, 345.0, 22.0 ],
                    "text": "jit.airplay.send~ @fps 60 @bitrate 8000 @audio 1 @perfstats 1"
                }
            },
            {
                "box": {
                    "id": "oRoute",
                    "maxclass": "newobj",
                    "numinlets": 6,
                    "numoutlets": 6,
                    "outlettype": [ "", "", "", "", "", "" ],
                    "patching_rect": [ 30.0, 445.0, 300.0, 22.0 ],
                    "text": "route status pin_required paired streaming connected"
                }
            },
            {
                "box": {
                    "id": "oPS",
                    "maxclass": "newobj",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 30.0, 480.0, 130.0, 22.0 ],
                    "text": "print state @popup 0"
                }
            },
            {
                "box": {
                    "id": "cFps",
                    "maxclass": "comment",
                    "numinlets": 1,
                    "numoutlets": 0,
                    "patching_rect": [ 240.0, 330.0, 240.0, 20.0 ],
                    "text": "declared fps (match your source rate):"
                }
            },
            {
                "box": {
                    "id": "nFps",
                    "maxclass": "number",
                    "numinlets": 1,
                    "numoutlets": 2,
                    "outlettype": [ "", "bang" ],
                    "parameter_enable": 0,
                    "patching_rect": [ 152.5, 329.0, 60.0, 22.0 ]
                }
            },
            {
                "box": {
                    "id": "mFps",
                    "maxclass": "message",
                    "numinlets": 2,
                    "numoutlets": 1,
                    "outlettype": [ "" ],
                    "patching_rect": [ 152.5, 355.0, 50.0, 22.0 ],
                    "text": "fps $1"
                }
            }
        ],
        "lines": [
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mConn", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mDisc", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mForget", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mFps", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mPair", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mPerf", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mPin", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mStart", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "mStop", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "mFps", 0 ],
                    "source": [ "nFps", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "mPin", 0 ],
                    "source": [ "nPin", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 1 ],
                    "source": [ "oGain", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oPS", 0 ],
                    "source": [ "oRoute", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oRoute", 0 ],
                    "source": [ "oSend", 1 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "uDev", 0 ],
                    "source": [ "oSend", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oGain", 0 ],
                    "source": [ "oTone", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "obj-1", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "obj-1", 0 ],
                    "source": [ "obj-4", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "mPerf", 0 ],
                    "source": [ "tPerf", 0 ]
                }
            },
            {
                "patchline": {
                    "destination": [ "oSend", 0 ],
                    "source": [ "uDev", 0 ]
                }
            }
        ],
        "autosave": 0
    }
}