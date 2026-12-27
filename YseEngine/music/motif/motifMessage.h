/*
  ==============================================================================

    motifMessage.h
    Created: 14 Apr 2015 6:18:09pm
    Author:  yvan

  ==============================================================================
*/

#ifndef MOTIFMESSAGE_H_INCLUDED
#define MOTIFMESSAGE_H_INCLUDED

#include "motif.hpp"
#include "../../headers/types.hpp"

namespace YSE {
  namespace MOTIF {

    /*
    Message objects are used to send messages from interface to implementation. In this
    case, a message will be sent from a motifInterfaceObject to a
    motifImplementationObject. They are a way to ensure threadsafe and lockfree communication
    between the two. The notes do not go this way: implementationObject::publish()
    hands them over as a whole.
    */
    class messageObject {
    public:
      /** The ID of a message defines how it will be stored in the implementation
       */
      MESSAGE ID;

      union {
        Flt floatValue; // LENGTH
        void* ptr; // FIRST_PITCH: the scale's implementation, retained for the motif
      };
    };

  } // namespace MOTIF
} // namespace YSE

#endif // MOTIFMESSAGE_H_INCLUDED
