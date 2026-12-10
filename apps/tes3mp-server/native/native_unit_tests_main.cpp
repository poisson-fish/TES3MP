#include <apps/openmw/mwclass/classes.hpp>
#include <tes3mp/test_support/test_runner.hpp>

int main(int argc, char** argv)
{
    MWClass::registerClasses();
    return TES3MP::TestSupport::runRegisteredTests(argc, argv);
}
