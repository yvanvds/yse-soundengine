{
  "object 0": {
    "ID": 0,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 1
        },
        "Count": 1
      },
      "output 1": {
        "0": {
          "Inlet": 1,
          "Object": 11
        },
        "Count": 1
      },
      "output 2": {
        "0": {
          "Inlet": 0,
          "Object": 9
        },
        "Count": 1
      },
      "output 3": {
        "Count": 0
      },
      "output 4": {
        "0": {
          "Inlet": 0,
          "Object": 2
        },
        "Count": 1
      }
    },
    "parms": "",
    "type": ".voice"
  },
  "object 1": {
    "ID": 1,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 3
        },
        "Count": 1
      }
    },
    "parms": "",
    "type": "~sig"
  },
  "object 10": {
    "ID": 10,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 11
        },
        "Count": 1
      }
    },
    "parms": "",
    "type": "~*"
  },
  "object 11": {
    "ID": 11,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 12
        },
        "Count": 1
      }
    },
    "parms": "",
    "type": "~*"
  },
  "object 12": {
    "ID": 12,
    "parms": "",
    "type": "~dac"
  },
  "object 13": {
    "ID": 13,
    "outputs": {
      "output 0": {
        "Count": 0
      },
      "output 1": {
        "Count": 0
      },
      "output 2": {
        "Count": 0
      }
    },
    "parms": "",
    "type": "~thispoly"
  },
  "object 2": {
    "ID": 2,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 1,
          "Object": 3
        },
        "Count": 1
      }
    },
    "parms": "2",
    "type": ".*"
  },
  "object 3": {
    "ID": 3,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 4
        },
        "Count": 1
      }
    },
    "parms": "",
    "type": "~+"
  },
  "object 4": {
    "ID": 4,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 5
        },
        "Count": 1
      }
    },
    "parms": "",
    "type": "~mtof"
  },
  "object 5": {
    "ID": 5,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 8
        },
        "Count": 1
      }
    },
    "parms": "",
    "type": "~saw"
  },
  "object 6": {
    "ID": 6,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 7
        },
        "Count": 1
      }
    },
    "parms": "1 0.3",
    "type": ".voicectl"
  },
  "object 7": {
    "ID": 7,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 1,
          "Object": 8
        },
        "Count": 1
      }
    },
    "parms": "5000",
    "type": ".*"
  },
  "object 8": {
    "ID": 8,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 0,
          "Object": 10
        },
        "Count": 1
      }
    },
    "parms": "1500",
    "type": "~lp"
  },
  "object 9": {
    "ID": 9,
    "outputs": {
      "output 0": {
        "0": {
          "Inlet": 1,
          "Object": 10
        },
        "1": {
          "Inlet": 0,
          "Object": 13
        },
        "Count": 2
      },
      "output 1": {
        "Count": 0
      },
      "output 2": {
        "Count": 0
      }
    },
    "parms": "5 200 0.6 300",
    "type": "~adsr"
  }
}