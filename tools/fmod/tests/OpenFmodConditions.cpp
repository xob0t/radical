// Adapter for boykopovar/OpenFmod's Studio::Condition. See ../README.md for the pin.
#include <OpenFmod/Studio/Condition.hpp>
#include <iostream>
#include <stdexcept>
#include <string>

int main() {
    std::string hex;
    bool stopping;
    float first, second;
    while (std::cin >> hex >> stopping >> first >> second) {
        std::string bytes;
        if (hex != "-") {
            if (hex.size() % 2) return 1;
            for (std::size_t i = 0; i < hex.size(); i += 2)
                bytes.push_back(static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16)));
        }
        OpenFmod::Studio::Condition condition(bytes);
        std::cout << condition.Evaluate([&](const OpenFmod::Bank::Guid& guid) {
            if (guid == OpenFmod::Bank::Guid{1}) return first;
            if (guid == OpenFmod::Bank::Guid{2}) return second;
            throw std::runtime_error("Unexpected synthetic parameter");
        }, stopping) << '\n';
    }
    return std::cin.eof() ? 0 : 1;
}
