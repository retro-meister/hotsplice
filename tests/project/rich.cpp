// C++ that leans on the runtime: containers, virtual calls, exceptions, lambdas and templates.
#include "shared.h"

#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

struct Shape
{
    virtual ~Shape() = default;
    virtual int area() const = 0;
};

struct Square : Shape
{
    int side;
    explicit Square(int side) : side(side) {}
    int area() const override { return side * side; }
};

static std::map<std::string, int> seen; // Must keep its contents across reloads.
static std::vector<Shape *> shapes;     // Objects made by old code, then called through new code.

template <typename T> static T add_all(const std::vector<T> &values)
{
    T total{};
    for (const T &value : values)
        total += value;
    return total;
}

static int risky(int value)
{
    if (value > 2)
        throw std::runtime_error("too big");
    return value;
}

// 9 from the square, 7 from the caught message, 6 from the lambda: 22.
int rich_value()
{
    if (shapes.empty())
        shapes.push_back(new Square(3));
    seen["calls"]++;
    int caught = 0;
    try
    {
        risky(5);
    }
    catch (const std::exception &error)
    {
        caught = (int)std::string(error.what()).size();
    }
    std::function<int(int)> scale = [](int value) { return value * 2; };
    return shapes[0]->area() + caught + scale(add_all(std::vector<int>{1, 2}));
}

int rich_calls() { return seen["calls"]; }
