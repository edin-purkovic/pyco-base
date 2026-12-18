// math.cpp - the matrix and quaternion operations the value types do not carry themselves.

#include "internal.h"

namespace pyco
{

    matrix4_t matrix4_multiply(const matrix4_t &first, const matrix4_t &second)
    {
        matrix4_t out;
        for (uint32_t column = 0; column < 4; column++)
        {
            for (uint32_t row = 0; row < 4; row++)
            {
                float32_t sum = 0.0f;
                for (uint32_t inner = 0; inner < 4; inner++)
                {
                    sum += first.elements[inner * 4 + row] * second.elements[column * 4 + inner];
                }
                out.elements[column * 4 + row] = sum;
            }
        }
        return out;
    }

    vector4_t matrix4_multiply_vector4(const matrix4_t &matrix, vector4_t vector)
    {
        const float32_t *elements = matrix.elements;
        return {
            elements[0] * vector.x + elements[4] * vector.y + elements[8] * vector.z + elements[12] * vector.w,
            elements[1] * vector.x + elements[5] * vector.y + elements[9] * vector.z + elements[13] * vector.w,
            elements[2] * vector.x + elements[6] * vector.y + elements[10] * vector.z + elements[14] * vector.w,
            elements[3] * vector.x + elements[7] * vector.y + elements[11] * vector.z + elements[15] * vector.w,
        };
    }

    vector3_t matrix4_transform_point(const matrix4_t &matrix, vector3_t point)
    {
        return vector4_xyz(matrix4_multiply_vector4(matrix, {point.x, point.y, point.z, 1.0f}));
    }

    vector3_t matrix4_transform_direction(const matrix4_t &matrix, vector3_t direction)
    {
        return vector4_xyz(matrix4_multiply_vector4(matrix, {direction.x, direction.y, direction.z, 0.0f}));
    }

    matrix4_t matrix4_transpose(const matrix4_t &matrix)
    {
        matrix4_t out;
        for (uint32_t column = 0; column < 4; column++)
        {
            for (uint32_t row = 0; row < 4; row++)
            {
                out.elements[column * 4 + row] = matrix.elements[row * 4 + column];
            }
        }
        return out;
    }

    matrix4_t matrix4_inverse(const matrix4_t &matrix)
    {
        const float32_t *element = matrix.elements;
        float32_t inverse[16];
        inverse[0] = element[5] * element[10] * element[15] - element[5] * element[11] * element[14] - element[9] * element[6] * element[15] + element[9] * element[7] * element[14] + element[13] * element[6] * element[11] - element[13] * element[7] * element[10];
        inverse[4] = -element[4] * element[10] * element[15] + element[4] * element[11] * element[14] + element[8] * element[6] * element[15] - element[8] * element[7] * element[14] - element[12] * element[6] * element[11] + element[12] * element[7] * element[10];
        inverse[8] = element[4] * element[9] * element[15] - element[4] * element[11] * element[13] - element[8] * element[5] * element[15] + element[8] * element[7] * element[13] + element[12] * element[5] * element[11] - element[12] * element[7] * element[9];
        inverse[12] = -element[4] * element[9] * element[14] + element[4] * element[10] * element[13] + element[8] * element[5] * element[14] - element[8] * element[6] * element[13] - element[12] * element[5] * element[10] + element[12] * element[6] * element[9];
        inverse[1] = -element[1] * element[10] * element[15] + element[1] * element[11] * element[14] + element[9] * element[2] * element[15] - element[9] * element[3] * element[14] - element[13] * element[2] * element[11] + element[13] * element[3] * element[10];
        inverse[5] = element[0] * element[10] * element[15] - element[0] * element[11] * element[14] - element[8] * element[2] * element[15] + element[8] * element[3] * element[14] + element[12] * element[2] * element[11] - element[12] * element[3] * element[10];
        inverse[9] = -element[0] * element[9] * element[15] + element[0] * element[11] * element[13] + element[8] * element[1] * element[15] - element[8] * element[3] * element[13] - element[12] * element[1] * element[11] + element[12] * element[3] * element[9];
        inverse[13] = element[0] * element[9] * element[14] - element[0] * element[10] * element[13] - element[8] * element[1] * element[14] + element[8] * element[2] * element[13] + element[12] * element[1] * element[10] - element[12] * element[2] * element[9];
        inverse[2] = element[1] * element[6] * element[15] - element[1] * element[7] * element[14] - element[5] * element[2] * element[15] + element[5] * element[3] * element[14] + element[13] * element[2] * element[7] - element[13] * element[3] * element[6];
        inverse[6] = -element[0] * element[6] * element[15] + element[0] * element[7] * element[14] + element[4] * element[2] * element[15] - element[4] * element[3] * element[14] - element[12] * element[2] * element[7] + element[12] * element[3] * element[6];
        inverse[10] = element[0] * element[5] * element[15] - element[0] * element[7] * element[13] - element[4] * element[1] * element[15] + element[4] * element[3] * element[13] + element[12] * element[1] * element[7] - element[12] * element[3] * element[5];
        inverse[14] = -element[0] * element[5] * element[14] + element[0] * element[6] * element[13] + element[4] * element[1] * element[14] - element[4] * element[2] * element[13] - element[12] * element[1] * element[6] + element[12] * element[2] * element[5];
        inverse[3] = -element[1] * element[6] * element[11] + element[1] * element[7] * element[10] + element[5] * element[2] * element[11] - element[5] * element[3] * element[10] - element[9] * element[2] * element[7] + element[9] * element[3] * element[6];
        inverse[7] = element[0] * element[6] * element[11] - element[0] * element[7] * element[10] - element[4] * element[2] * element[11] + element[4] * element[3] * element[10] + element[8] * element[2] * element[7] - element[8] * element[3] * element[6];
        inverse[11] = -element[0] * element[5] * element[11] + element[0] * element[7] * element[9] + element[4] * element[1] * element[11] - element[4] * element[3] * element[9] - element[8] * element[1] * element[7] + element[8] * element[3] * element[5];
        inverse[15] = element[0] * element[5] * element[10] - element[0] * element[6] * element[9] - element[4] * element[1] * element[10] + element[4] * element[2] * element[9] + element[8] * element[1] * element[6] - element[8] * element[2] * element[5];

        float32_t determinant = element[0] * inverse[0] + element[1] * inverse[4] + element[2] * inverse[8] + element[3] * inverse[12];
        if (determinant == 0.0f)
        {
            return matrix4_identity();
        }
        float32_t inverse_determinant = 1.0f / determinant;
        matrix4_t out;
        for (uint32_t element_index = 0; element_index < 16; element_index++)
        {
            out.elements[element_index] = inverse[element_index] * inverse_determinant;
        }
        return out;
    }

    matrix4_t matrix4_translate(vector3_t translation)
    {
        matrix4_t out = matrix4_identity();
        out.elements[12] = translation.x;
        out.elements[13] = translation.y;
        out.elements[14] = translation.z;
        return out;
    }

    matrix4_t matrix4_scale(vector3_t scale)
    {
        matrix4_t out = matrix4_identity();
        out.elements[0] = scale.x;
        out.elements[5] = scale.y;
        out.elements[10] = scale.z;
        return out;
    }

    matrix4_t matrix4_rotate(vector3_t axis, float32_t radians)
    {
        vector3_t unit_axis = vector3_normalize(axis);
        float32_t cosine = cosf(radians);
        float32_t sine = sinf(radians);
        float32_t one_minus_cosine = 1.0f - cosine;
        matrix4_t out = matrix4_identity();
        matrix4_set(out, 0, 0, cosine + unit_axis.x * unit_axis.x * one_minus_cosine);
        matrix4_set(out, 0, 1, unit_axis.x * unit_axis.y * one_minus_cosine - unit_axis.z * sine);
        matrix4_set(out, 0, 2, unit_axis.x * unit_axis.z * one_minus_cosine + unit_axis.y * sine);
        matrix4_set(out, 1, 0, unit_axis.y * unit_axis.x * one_minus_cosine + unit_axis.z * sine);
        matrix4_set(out, 1, 1, cosine + unit_axis.y * unit_axis.y * one_minus_cosine);
        matrix4_set(out, 1, 2, unit_axis.y * unit_axis.z * one_minus_cosine - unit_axis.x * sine);
        matrix4_set(out, 2, 0, unit_axis.z * unit_axis.x * one_minus_cosine - unit_axis.y * sine);
        matrix4_set(out, 2, 1, unit_axis.z * unit_axis.y * one_minus_cosine + unit_axis.x * sine);
        matrix4_set(out, 2, 2, cosine + unit_axis.z * unit_axis.z * one_minus_cosine);
        return out;
    }

    matrix4_t matrix4_rotate_x(float32_t radians) { return matrix4_rotate({1, 0, 0}, radians); }
    matrix4_t matrix4_rotate_y(float32_t radians) { return matrix4_rotate({0, 1, 0}, radians); }
    matrix4_t matrix4_rotate_z(float32_t radians) { return matrix4_rotate({0, 0, 1}, radians); }

    // Left-handed, clip z in [0, 1]. Matches SDL_GPU / D3D / Metal conventions.
    matrix4_t matrix4_perspective(float32_t field_of_view_y_radians, float32_t aspect, float32_t near_z, float32_t far_z)
    {
        float32_t focal = 1.0f / tanf(field_of_view_y_radians * 0.5f);
        matrix4_t out = {};
        matrix4_set(out, 0, 0, focal / aspect);
        matrix4_set(out, 1, 1, focal);
        matrix4_set(out, 2, 2, far_z / (far_z - near_z));
        matrix4_set(out, 2, 3, -(near_z * far_z) / (far_z - near_z));
        matrix4_set(out, 3, 2, 1.0f);
        return out;
    }

    matrix4_t matrix4_orthographic(float32_t left, float32_t right, float32_t bottom, float32_t top, float32_t near_z, float32_t far_z)
    {
        matrix4_t out = matrix4_identity();
        matrix4_set(out, 0, 0, 2.0f / (right - left));
        matrix4_set(out, 1, 1, 2.0f / (top - bottom));
        matrix4_set(out, 2, 2, 1.0f / (far_z - near_z));
        matrix4_set(out, 0, 3, -(right + left) / (right - left));
        matrix4_set(out, 1, 3, -(top + bottom) / (top - bottom));
        matrix4_set(out, 2, 3, -near_z / (far_z - near_z));
        return out;
    }

    matrix4_t matrix4_look_at(vector3_t eye, vector3_t target, vector3_t up)
    {
        vector3_t forward = vector3_normalize(vector3_subtract(target, eye)); // +z in view space
        vector3_t right = vector3_normalize(vector3_cross(up, forward));
        vector3_t true_up = vector3_cross(forward, right);
        matrix4_t out = matrix4_identity();
        matrix4_set(out, 0, 0, right.x);
        matrix4_set(out, 0, 1, right.y);
        matrix4_set(out, 0, 2, right.z);
        matrix4_set(out, 1, 0, true_up.x);
        matrix4_set(out, 1, 1, true_up.y);
        matrix4_set(out, 1, 2, true_up.z);
        matrix4_set(out, 2, 0, forward.x);
        matrix4_set(out, 2, 1, forward.y);
        matrix4_set(out, 2, 2, forward.z);
        matrix4_set(out, 0, 3, -vector3_dot(right, eye));
        matrix4_set(out, 1, 3, -vector3_dot(true_up, eye));
        matrix4_set(out, 2, 3, -vector3_dot(forward, eye));
        return out;
    }

    quaternion_t quaternion_from_axis_angle(vector3_t axis, float32_t radians)
    {
        vector3_t unit_axis = vector3_normalize(axis);
        float32_t sine = sinf(radians * 0.5f);
        return {unit_axis.x * sine, unit_axis.y * sine, unit_axis.z * sine, cosf(radians * 0.5f)};
    }

    // qy * qx * qz written out: the half angles' sines and cosines, in float64 so the last bit is the cast's
    quaternion_t quaternion_from_euler(vector3_t radians)
    {
        float64_t sine_x = sin((float64_t)radians.x * 0.5), cosine_x = cos((float64_t)radians.x * 0.5);
        float64_t sine_y = sin((float64_t)radians.y * 0.5), cosine_y = cos((float64_t)radians.y * 0.5);
        float64_t sine_z = sin((float64_t)radians.z * 0.5), cosine_z = cos((float64_t)radians.z * 0.5);
        return {
            (float32_t)(cosine_y * sine_x * cosine_z + sine_y * cosine_x * sine_z),
            (float32_t)(sine_y * cosine_x * cosine_z - cosine_y * sine_x * sine_z),
            (float32_t)(cosine_y * cosine_x * sine_z - sine_y * sine_x * cosine_z),
            (float32_t)(cosine_y * cosine_x * cosine_z + sine_y * sine_x * sine_z),
        };
    }

    // an angle atan2 answered as -pi is the same turn as pi, which the range keeps
    static float64_t _half_open_angle(float64_t radians)
    {
        constexpr float64_t pi = 3.14159265358979323846;
        return radians <= -pi ? pi : radians;
    }

    // From the rotation's matrix R = Ry * Rx * Rz: sin x is -R[1][2], z comes from R's second row, and y from
    // R * Rz^T = Ry * Rx, whose first column is (cos y, 0, -sin y) at every x - so y takes whatever z left of the
    // turn, a pole's z of 0 included, and the three angles make the rotation again.
    vector3_t quaternion_to_euler(quaternion_t rotation)
    {
        float64_t x = rotation.x, y = rotation.y, z = rotation.z, w = rotation.w;
        float64_t length = sqrt(x * x + y * y + z * z + w * w);
        if (length <= 0.0)
        {
            return {0.0f, 0.0f, 0.0f};
        }
        x /= length;
        y /= length;
        z /= length;
        w /= length;
        float64_t row0_column0 = 1.0 - 2.0 * (y * y + z * z);
        float64_t row0_column1 = 2.0 * (x * y - w * z);
        float64_t row1_column0 = 2.0 * (x * y + w * z);
        float64_t row1_column1 = 1.0 - 2.0 * (x * x + z * z);
        float64_t row1_column2 = 2.0 * (y * z - w * x);
        float64_t row2_column0 = 2.0 * (x * z - w * y);
        float64_t row2_column1 = 2.0 * (y * z + w * x);
        float64_t sine_x = -row1_column2;
        sine_x = sine_x > 1.0 ? 1.0 : (sine_x < -1.0 ? -1.0 : sine_x);
        // a pole is only what a float32 rounds to one: y takes whatever z leaves, so a z still measured is kept
        float64_t angle_z = 0.0;
        if (fabs(sine_x) <= 1.0 - 1e-12)
        {
            angle_z = atan2(row1_column0, row1_column1);
        }
        float64_t sine_z = sin(angle_z), cosine_z = cos(angle_z);
        float64_t angle_y = atan2(-(row2_column0 * cosine_z - row2_column1 * sine_z), row0_column0 * cosine_z - row0_column1 * sine_z);
        float64_t angle_x = atan2(sine_x, sqrt(1.0 - sine_x * sine_x));
        return {(float32_t)angle_x, (float32_t)_half_open_angle(angle_y), (float32_t)_half_open_angle(angle_z)};
    }

    quaternion_t quaternion_multiply(quaternion_t first, quaternion_t second)
    {
        return {
            first.w * second.x + first.x * second.w + first.y * second.z - first.z * second.y,
            first.w * second.y - first.x * second.z + first.y * second.w + first.z * second.x,
            first.w * second.z + first.x * second.y - first.y * second.x + first.z * second.w,
            first.w * second.w - first.x * second.x - first.y * second.y - first.z * second.z,
        };
    }

    quaternion_t quaternion_normalize(quaternion_t quaternion)
    {
        float32_t length = sqrtf(quaternion.x * quaternion.x + quaternion.y * quaternion.y + quaternion.z * quaternion.z + quaternion.w * quaternion.w);
        if (length <= 0.0f)
        {
            return quaternion_identity();
        }
        float32_t inverse_length = 1.0f / length;
        return {quaternion.x * inverse_length, quaternion.y * inverse_length, quaternion.z * inverse_length, quaternion.w * inverse_length};
    }

    quaternion_t quaternion_slerp(quaternion_t first, quaternion_t second, float32_t amount)
    {
        float32_t cosine_theta = first.x * second.x + first.y * second.y + first.z * second.z + first.w * second.w;
        if (cosine_theta < 0.0f)
        {
            second = {-second.x, -second.y, -second.z, -second.w};
            cosine_theta = -cosine_theta;
        }
        float32_t weight_first, weight_second;
        if (cosine_theta > 0.9995f)
        {
            weight_first = 1.0f - amount;
            weight_second = amount;
        }
        else
        {
            float32_t theta = acosf(cosine_theta);
            float32_t sine_theta = sinf(theta);
            weight_first = sinf((1.0f - amount) * theta) / sine_theta;
            weight_second = sinf(amount * theta) / sine_theta;
        }
        return quaternion_normalize({
            first.x * weight_first + second.x * weight_second,
            first.y * weight_first + second.y * weight_second,
            first.z * weight_first + second.z * weight_second,
            first.w * weight_first + second.w * weight_second,
        });
    }

    vector3_t quaternion_rotate(quaternion_t quaternion, vector3_t vector)
    {
        vector3_t axis_part = {quaternion.x, quaternion.y, quaternion.z};
        vector3_t twice_cross = vector3_scale(vector3_cross(axis_part, vector), 2.0f);
        return vector3_add(vector, vector3_add(vector3_scale(twice_cross, quaternion.w), vector3_cross(axis_part, twice_cross)));
    }

    matrix4_t quaternion_to_matrix4(quaternion_t quaternion)
    {
        float32_t xx = quaternion.x * quaternion.x, yy = quaternion.y * quaternion.y, zz = quaternion.z * quaternion.z;
        float32_t xy = quaternion.x * quaternion.y, xz = quaternion.x * quaternion.z, yz = quaternion.y * quaternion.z;
        float32_t wx = quaternion.w * quaternion.x, wy = quaternion.w * quaternion.y, wz = quaternion.w * quaternion.z;
        matrix4_t out = matrix4_identity();
        matrix4_set(out, 0, 0, 1.0f - 2.0f * (yy + zz));
        matrix4_set(out, 0, 1, 2.0f * (xy - wz));
        matrix4_set(out, 0, 2, 2.0f * (xz + wy));
        matrix4_set(out, 1, 0, 2.0f * (xy + wz));
        matrix4_set(out, 1, 1, 1.0f - 2.0f * (xx + zz));
        matrix4_set(out, 1, 2, 2.0f * (yz - wx));
        matrix4_set(out, 2, 0, 2.0f * (xz - wy));
        matrix4_set(out, 2, 1, 2.0f * (yz + wx));
        matrix4_set(out, 2, 2, 1.0f - 2.0f * (xx + yy));
        return out;
    }

    // ============================================================================
    // curve arithmetic
    // ============================================================================
    // Two things a curve is made of that have no state, no context and nothing to allocate.
    // They are here rather than in a component because two component families each need one
    // of them - the ui's easing and its curve editor share the first, the charts' smooth line
    // mark and the same editor share the second - and a component may not include another
    // component's internal header. Copying either is the failure this is written to avoid:
    // two numeric inversions agree only to the looser of their tolerances, and two copies of
    // a limiter drift the first time one of them is fixed.

    static float32_t _bezier_axis(float32_t first, float32_t second, float32_t amount)
    {
        // The cubic with p0 = 0 and p3 = 1, on one axis.
        float32_t inverse = 1.0f - amount;
        return 3.0f * inverse * inverse * amount * first + 3.0f * inverse * amount * amount * second + amount * amount * amount;
    }

    static float32_t _bezier_axis_slope(float32_t first, float32_t second, float32_t amount)
    {
        float32_t inverse = 1.0f - amount;
        return 3.0f * inverse * inverse * first + 6.0f * inverse * amount * (second - first) + 3.0f * amount * amount * (1.0f - second);
    }

    float32_t bezier_parameter(float32_t first_x, float32_t second_x, float32_t x)
    {
        // x outside 0..1 is not a curve anyone can mean: it would make x non-monotone in t and
        // the inversion below meaningless. CSS clamps the control points and so does this.
        float32_t first = clamp(first_x, 0.0f, 1.0f);
        float32_t second = clamp(second_x, 0.0f, 1.0f);
        float32_t target = clamp(x, 0.0f, 1.0f);
        if (target <= 0.0f)
        {
            return 0.0f;
        }
        if (target >= 1.0f)
        {
            return 1.0f;
        }
        // The identity parameterisation, which is both the commonest case - every `linear` and
        // `automatic` side produces it - and the one whose answer is exact.
        if (first == 1.0f / 3.0f && second == 2.0f / 3.0f)
        {
            return target;
        }
        // Newton from x itself, which is within a few percent of t for any curve a person draws.
        // A flat spot is where Newton diverges, so a step that would leave 0..1 or divide by a
        // slope too small to trust hands the rest to the bisection below, which cannot diverge.
        float32_t guess = target;
        for (uint32_t iteration = 0; iteration < 8; iteration++)
        {
            float32_t error = _bezier_axis(first, second, guess) - target;
            if (fabsf(error) < BEZIER_EASE_TOLERANCE)
            {
                return guess;
            }
            float32_t slope = _bezier_axis_slope(first, second, guess);
            if (slope < 1.0e-4f)
            {
                break;
            }
            float32_t stepped = guess - error / slope;
            if (!(stepped > 0.0f && stepped < 1.0f))
            {
                break;
            }
            guess = stepped;
        }
        float32_t low = 0.0f;
        float32_t high = 1.0f;
        guess = clamp(guess, 0.0f, 1.0f);
        // 40 halvings of a unit interval is far past where a float32 tells two answers apart, so
        // the tolerance is what ends this and the count is only the guard.
        for (uint32_t iteration = 0; iteration < 40; iteration++)
        {
            float32_t value = _bezier_axis(first, second, guess);
            if (fabsf(value - target) < BEZIER_EASE_TOLERANCE)
            {
                break;
            }
            if (value < target)
            {
                low = guess;
            }
            else
            {
                high = guess;
            }
            guess = (low + high) * 0.5f;
        }
        return guess;
    }

    float32_t bezier_ease(vector2_t first, vector2_t second, float32_t x)
    {
        // y is free - unclamped, and not part of the inversion - which is what lets a curve
        // overshoot its endpoint and come back.
        return _bezier_axis(first.y, second.y, bezier_parameter(first.x, second.x, x));
    }

    // The secant of one segment, recomputed wherever it is wanted rather than kept in an array:
    // three divides a point against an allocator parameter and a failure path. The guard on a
    // run of zero is what keeps two points at one x from producing an infinity that then
    // poisons every limited slope around it.
    static float32_t _secant(const vector2_t *points, uint32_t index)
    {
        float32_t run = points[index + 1].x - points[index].x;
        return fabsf(run) > 1.0e-6f ? (points[index + 1].y - points[index].y) / run : 0.0f;
    }

    void monotone_slopes(const vector2_t *points, uint32_t count, float32_t *out_slopes)
    {
        if (!points || !out_slopes || !count)
        {
            return;
        }
        if (count == 1)
        {
            out_slopes[0] = 0.0f;
            return;
        }
        out_slopes[0] = _secant(points, 0);
        out_slopes[count - 1] = _secant(points, count - 2);
        for (uint32_t index = 1; index + 1 < count; index++)
        {
            float32_t before = _secant(points, index - 1);
            float32_t after = _secant(points, index);
            // a sign change is a local extreme: the tangent there is flat, which is what stops
            // the curve leaving the interval of its neighbours
            out_slopes[index] = before * after <= 0.0f ? 0.0f : (before + after) * 0.5f;
        }
        // Fritsch-Carlson's circle limiter, a forward sweep that writes back - so a point's
        // tangent is not a function of its own two neighbours and this cannot be answered one
        // point at a time. That is the whole reason the signature is an array.
        for (uint32_t index = 0; index + 1 < count; index++)
        {
            float32_t span = _secant(points, index);
            if (fabsf(span) < 1.0e-9f)
            {
                out_slopes[index] = 0.0f;
                out_slopes[index + 1] = 0.0f;
                continue;
            }
            float32_t alpha = out_slopes[index] / span;
            float32_t beta = out_slopes[index + 1] / span;
            float32_t magnitude = alpha * alpha + beta * beta;
            if (magnitude > 9.0f)
            {
                float32_t factor = 3.0f / sqrtf(magnitude);
                out_slopes[index] = factor * alpha * span;
                out_slopes[index + 1] = factor * beta * span;
            }
        }
    }

    // ============================================================================
    // random
    // ============================================================================

} // namespace pyco
