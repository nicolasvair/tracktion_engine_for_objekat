/*
    ,--.                     ,--.     ,--.  ,--.
  ,-'  '-.,--.--.,--,--.,---.|  |,-.,-'  '-.`--' ,---. ,--,--,      Copyright 2024
  '-.  .-'|  .--' ,-.  | .--'|     /'-.  .-',--.| .-. ||      \   Tracktion Software
    |  |  |  |  \ '-'  \ `--.|  \  \  |  |  |  |' '-' '|  ||  |       Corporation
    `---' `--'   `--`--'`---'`--'`--' `---' `--' `---' `--''--'

    Tracktion Engine uses a GPL/commercial licence - see LICENCE.md for details.
*/

// objekat 0055 — public (inclus par tracktion_engine.h) pour que l'hôte calcule le même W.

#pragma once

namespace tracktion::inline engine
{

/** Patch local Objekat — 0055 : la vitesse AUTOMATISÉE d'un clip (varispeed variable).

    Une courbe de vitesse en DEMI-TONS, linéaire par morceaux, posée en secondes RELATIVES au
    début du clip (le temps-clip, avant la vitesse). Elle remplace la multiplication
    « temps-clip × speedRatio » d'EditToClipTimeReader par l'intégrale de la vitesse :
        source(t) = W(t) = ∫₀ᵗ 2^(st(τ)/12) dτ
    Forme close par segment (l'exponentielle d'une droite s'intègre exactement), plateau avant le
    premier point et après le dernier, comme toute automation. Le lecteur rééchantillonne déjà
    à la vitesse MOYENNE de chaque bloc (TimeRangeReader : longueur source / longueur edit) :
    rien d'autre n'a à changer dans la chaîne.

    Le modèle Objekat calcule la MÊME fonction (SpeedWarp.swift) pour la waveform et la durée :
    les deux doivent rester des miroirs.

    Transport : la propriété `objSpeedWarp` de l'état du clip, « t:st;t:st;… » — elle vit dans
    l'arbre, donc suit un clone de rendu (bake, consolidation, export) sans rien de plus.
*/
struct ClipTimeWarp
{
    std::vector<double> times, semitones, cumulative;   // cumulative[i] = C(times[i]), C(times[0]) = 0
    double originOffset = 0.0;                          // C(0), pour que W(0) = 0
    size_t hash = 0;

    static std::shared_ptr<const ClipTimeWarp> fromString (const juce::String& text)
    {
        if (text.isEmpty())
            return {};

        auto w = std::make_shared<ClipTimeWarp>();

        for (auto& pair : juce::StringArray::fromTokens (text, ";", ""))
        {
            const auto t  = pair.upToFirstOccurrenceOf (":", false, false).getDoubleValue();
            const auto st = pair.fromFirstOccurrenceOf (":", false, false).getDoubleValue();

            if (! w->times.empty() && t <= w->times.back())
                continue;   // strictement croissant : un doublon ne porte rien

            w->times.push_back (t);
            w->semitones.push_back (juce::jlimit (-48.0, 48.0, st));
        }

        if (w->times.empty())
            return {};

        w->cumulative.resize (w->times.size(), 0.0);

        for (size_t i = 1; i < w->times.size(); ++i)
            w->cumulative[i] = w->cumulative[i - 1] + segmentIntegral (i - 1, w->times[i], *w);

        w->originOffset = w->cumulativeAt (0.0);
        w->hash = (size_t) text.hashCode64();
        return w;
    }

    static double rate (double st)    { return std::exp2 (st / 12.0); }

    /** ∫ de times[i] à τ (τ dans le segment i), forme close. */
    static double segmentIntegral (size_t i, double tau, const ClipTimeWarp& w)
    {
        const auto t0 = w.times[i], t1 = w.times[i + 1];
        const auto s0 = w.semitones[i], s1 = w.semitones[i + 1];
        const auto dt = tau - t0;

        if (std::abs (s1 - s0) < 1.0e-9 || t1 <= t0)
            return rate (s0) * dt;

        const auto b = (s1 - s0) / (t1 - t0);              // demi-tons par seconde
        return 12.0 / (b * std::log (2.0)) * (rate (s0 + b * dt) - rate (s0));
    }

    double cumulativeAt (double t) const
    {
        if (t <= times.front())
            return rate (semitones.front()) * (t - times.front());

        if (t >= times.back())
            return cumulative.back() + rate (semitones.back()) * (t - times.back());

        const auto it = std::upper_bound (times.begin(), times.end(), t);
        const auto i = (size_t) std::distance (times.begin(), it) - 1;
        return cumulative[i] + segmentIntegral (i, t, *this);
    }

    /** Secondes SOURCE parcourues depuis le début du clip à `clipSeconds` (négatif avant). */
    double sourceAt (double clipSeconds) const    { return cumulativeAt (clipSeconds) - originOffset; }
};

} // namespace tracktion::inline engine
