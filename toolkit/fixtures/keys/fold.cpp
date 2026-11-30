#include "modeStrings.h"
#include "modes.h"

constexpr const char* constexprPointer = "fast";
constexpr char constexprArray[] = "typo";
const std::string constString = "slow";
const std::string constBraced{ "typo" };
const std::string constConstructed("fast");
const std::string constTemporary = std::string("typo");
const std::string constCopied = constBraced;
const std::string constRepeated(3, 'x');
std::string make(const char*);
const std::string constFromCall = make("fast");
const std::string constJoined = std::string("fa") + "st";
constexpr std::string_view constView = "fast";
std::string mutableString = "fast";

void fold(const char* parameter)
{
    setMode(0, constexprPointer);
    setMode(0, constexprArray);
    modeString("typo");
    modeString("fast");
    modeString(constString);
    modeString(constBraced);
    modeString(constConstructed);
    modeString(constTemporary);
    modeString(constCopied);
    modeString(constRepeated);
    modeString(constFromCall);
    modeString(constJoined);
    modeString(mutableString);
    modeString(std::string("typo"));
    modeString(std::string("fast"));
    modeString(std::string(parameter));
    modeString(parameter);
    modeView("typo");
    modeView(constView);
    modeView(std::string_view("typo"));
    modeView(constString);
    {
        const char* const shadow = "typo";
        {
            const char* shadow = parameter;
            setMode(0, shadow);
        }
        setMode(0, shadow);
    }
}
