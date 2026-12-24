import {Converter} from './vendor/opencc-js.js';
import { russian } from './russian.js';

let language = "zh-CN";
const convertTraditional = Converter({from:"cn",to:"tw"});
const traditionalCache = new Map();

export function localizeChinese(value, locale = language) {
  if (locale !== "zh-TW" || typeof value !== "string" || !value) return value;
  if (traditionalCache.has(value)) return traditionalCache.get(value);
  const converted = convertTraditional(value);
  if (traditionalCache.size >= 512) traditionalCache.delete(traditionalCache.keys().next().value);
  traditionalCache.set(value, converted);
  return converted;
}

// Persistence and rendering belong to the caller; only explicit UI copy is translated.
export function setLanguage(value) {
  language = value === "ru" || value === "en" || value === "zh-TW" ? value : "zh-CN";
  return language;
}

export function getLanguage() {
  return language;
}

export function t(chinese, english = chinese, ru) {
  if (language === "ru") return ru ?? (Object.hasOwn(russian, english) ? russian[english] : english);
  return language === "en" ? english : localizeChinese(chinese);
}
