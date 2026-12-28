/*
  ==============================================================================

    voiceParameters.hpp
    The parameters of a voice type, by name (issue #1586).

  ==============================================================================
*/

#ifndef YSE_SYNTH_VOICEPARAMETERS_HPP
#define YSE_SYNTH_VOICEPARAMETERS_HPP

#include <string>
#include <string_view>
#include <vector>

#include "../headers/defines.hpp"
#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    /**
     *  @brief What a host has to know of one parameter of a voice type to show a
     *         control for it. ``YSE::patcherParameter`` is the same for a patch.
     */
    struct voiceParameter {
      /** @brief The name to set and read it by: lower case with underscores. */
      std::string name;
      /** @brief The value it starts at. */
      Flt defaultValue = 0.f;
      /** @brief The lowest value ``set`` gives it. */
      Flt minimum = 0.f;
      /** @brief The highest value ``set`` gives it. */
      Flt maximum = 1.f;
      /** @brief What the number means, such as ``"Hz"``; empty for a plain number. */
      std::string unit;
      /** @brief For a choice, such as a waveform, the names of its values: the
       *         value is the index of the label. Empty for any other parameter. */
      std::vector<std::string> labels;
    };

    /**
     *  @brief The parameters of the voices of one synth group, by index and by
     *         name.
     *
     *  Get one from ``synth::parameterList``. The list does not change, only the
     *  values do. The voices of a group share them, and hear a new value at their
     *  next block, also in the middle of a note.
     *
     *  Any thread may call any function, while voices play. Nothing here
     *  allocates or locks.
     *
     *  To give a voice type of your own a list, keep its settings in an object
     *  that all its clones share, with an atomic for each. Make the list from
     *  those, and return it from ``dspVoice::parameterList``:
     *
     *  @code
     *  struct bellPatch {
     *    aFlt decay{2.f};
     *    aInt metal{0};
     *    voiceParameters list{{{"decay", decay, 0.1f, 20.f, "s"},
     *                          {"metal", metal, {"brass", "steel"}}}};
     *  };
     *  @endcode
     */
    class API voiceParameters {
    public:
      /** @brief A parameter and the atomic that holds its value. The default is
       *         the value the atomic has when the list is made. */
      struct API entry {
        /** @brief A number from @p minimum to @p maximum. */
        entry(std::string name, aFlt& value, Flt minimum, Flt maximum,
              std::string unit = std::string());
        /** @brief A choice: @p value is an index in @p labels. */
        entry(std::string name, aInt& value, std::vector<std::string> labels);

        voiceParameter info; ///< What the host sees.
        aFlt* number = nullptr; ///< The value of a number; null for a choice.
        aInt* choice = nullptr; ///< The value of a choice; null for a number.
      };

      /** @brief A list of @p entries. Their names must differ, and the atomics
       *         must exist as long as the list does. */
      explicit voiceParameters(std::vector<entry> entries);

      voiceParameters(const voiceParameters&) = delete;
      voiceParameters& operator=(const voiceParameters&) = delete;

      /** @brief How many parameters there are. */
      int size() const;

      /** @brief What parameter @p index is, or null when there is none. Valid as
       *         long as the list. */
      const voiceParameter* info(int index) const;

      /** @brief The index of the parameter called @p name, or -1. */
      int find(std::string_view name) const;

      /** @brief Set a parameter. A value outside its range is brought into it, and
       *         for a choice it is rounded to the nearest index.
       *  @return False, with nothing changed, when there is no such parameter or
       *          @p value is not a finite number. */
      bool set(int index, Flt value);
      /** @brief Set the parameter called @p name, in the same way. */
      bool set(std::string_view name, Flt value);

      /** @brief Read a parameter. It can be outside its range when the voice type
       *         has other setters that allow that.
       *  @return False, with @p value unchanged, when there is no such parameter. */
      bool get(int index, Flt& value) const;
      /** @brief Read the parameter called @p name, in the same way. */
      bool get(std::string_view name, Flt& value) const;

    private:
      const std::vector<entry> entries;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_VOICEPARAMETERS_HPP
