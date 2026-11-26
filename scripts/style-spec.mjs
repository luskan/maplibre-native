import referenceSpec from './style-spec-reference/v8.json' with { type: "json" };

/** @type {any} */
let modifiedReferenceSpec = referenceSpec;

modifiedReferenceSpec.layout_line['line-road-composite'] = {
  type: 'boolean', default: false, 'property-type': 'data-constant',
  doc: 'Render an opaque road profile with a tile protection field on OpenGL.'
};
modifiedReferenceSpec.layout_line['line-traffic-role'] = {
  type: 'number', default: 0, minimum: 0, maximum: 2, 'property-type': 'data-constant',
  doc: 'Use of the per vertex traffic code on OpenGL. 0 none, 1 draws the traffic profile, 2 hides the line under a traffic profile.'
};
modifiedReferenceSpec.paint_line['line-road-fill-width'] = {
  ...referenceSpec.paint_line['line-width'], default: 0,
  doc: 'Inner width of the composite road profile in logical pixels.'
};
modifiedReferenceSpec.paint_line['line-road-casing-color'] = {
  ...referenceSpec.paint_line['line-color'], default: 'rgba(0,0,0,0)',
  doc: 'Outer color of the composite road profile.'
};
modifiedReferenceSpec.paint_line['line-traffic-left-color'] = {
  ...referenceSpec.paint_line['line-color'], default: 'rgba(0,0,0,0)',
  doc: 'Left-side color of a solid OpenGL line. Transparency selects line-color.'
};
modifiedReferenceSpec.paint_line['line-traffic-marker'] = {
  ...referenceSpec.paint_line['line-width'], default: 0, minimum: -320, maximum: 320,
  doc: 'OpenGL traffic profile. Zero uses ordinary paint. Positive codes pack category, split, lane and direction. Negative codes suppress the underlying casing.'
};
modifiedReferenceSpec.paint_line['line-traffic-origin'] = {
  ...referenceSpec.paint_line['line-width'], default: 0, minimum: -1000000000,
  doc: 'Distance from the road origin to the start of this clipped line in canonical tile units.'
};
modifiedReferenceSpec.paint_line['line-road-guard-width'] = {
  ...referenceSpec.paint_line['line-width'], default: 0, 'property-type': 'data-constant',
  expression: { interpolated: true, parameters: ['zoom'] },
  doc: 'Conservative widest road width used to protect openings, or zero for a local faded profile.'
};
modifiedReferenceSpec.paint_line['line-road-length'] = {
  ...referenceSpec.paint_line['line-width'], default: 0,
  doc: 'Packed tile-unit length of a local faded road profile.'
};
modifiedReferenceSpec.paint_line['line-road-profile-range'] = {
  ...referenceSpec.paint_line['line-width'], default: 2047, minimum: -4194304, maximum: 4194303,
  expression: { interpolated: false, parameters: ['feature'] },
  doc: 'Range of a local road profile as two 11-bit normalized positions. A negative value also reverses the traffic sides.'
};

// https://github.com/maplibre/maplibre-native/issues/250
delete modifiedReferenceSpec['layout_symbol']['text-rotation-alignment']["values"]['viewport-glyph']

// https://github.com/maplibre/maplibre-native/issues/251
delete modifiedReferenceSpec['layout_symbol']['icon-overlap'];
delete modifiedReferenceSpec['layout_symbol']['text-overlap'];
modifiedReferenceSpec["layout_symbol"]["text-allow-overlap"]["requires"] = referenceSpec["layout_symbol"]["text-allow-overlap"]["requires"].filter(val => JSON.stringify(val) !== '{"!":"text-overlap"}');
modifiedReferenceSpec["layout_symbol"]["text-allow-overlap"]["requires"] = referenceSpec["layout_symbol"]["icon-allow-overlap"]["requires"].filter(val => JSON.stringify(val) !== '{"!":"icon-overlap"}');

modifiedReferenceSpec.layer.type.values["location-indicator"] = {};
modifiedReferenceSpec["layout_location-indicator"] = {
  "top-image": {
      "type": "resolvedImage",
      "property-type": "data-constant",
      "expression": {
          "interpolated": false,
          "parameters": [
              "zoom"
          ]
      },
      "doc": "Name of image in sprite to use as the top of the location indicator."
  },
  "bearing-image": {
      "type": "resolvedImage",
      "property-type": "data-constant",
      "expression": {
          "interpolated": false,
          "parameters": [
              "zoom"
          ]
      },
      "doc": "Name of image in sprite to use as the middle of the location indicator."
  },
  "shadow-image": {
      "type": "resolvedImage",
      "property-type": "data-constant",
      "expression": {
          "interpolated": false,
          "parameters": [
              "zoom"
          ]
      },
      "doc": "Name of image in sprite to use as the background of the location indicator."
  }
};

modifiedReferenceSpec["paint_location-indicator"] = {
  "perspective-compensation": {
      "type": "number",
      "default": "0.85",
      "property-type": "data-constant",
      "expression": {
          "interpolated": true,
          "parameters": [
              "zoom"
          ]
      },
      "doc": "The amount of the perspective compensation, between 0 and 1. A value of 1 produces a location indicator of constant width across the screen. A value of 0 makes it scale naturally according to the viewing projection."
  },
  "image-tilt-displacement": {
      "type": "number",
      "property-type": "data-constant",
      "default": "0",
      "units": "pixels",
      "expression": {
          "interpolated": true,
          "parameters": [
              "zoom"
          ]
      },
      "doc": "The displacement off the center of the top image and the shadow image when the pitch of the map is greater than 0. This helps producing a three-dimensional appearance."
  },
  "bearing": {
      "type": "number",
      "default": 0,
      "period": 360,
      "units": "degrees",
      "property-type": "data-constant",
      "expression": {
          "interpolated": false,
          "parameters": [ ]
      },
      "transition": true,
      "doc": "The bearing of the location indicator."
  },
  "location": {
      "type": "array",
      "default": [
          0.0,
          0.0,
          0.0
      ],
      "length": 3,
      "value": "number",
      "property-type": "data-constant",
      "expression": {
          "interpolated": true,
          "parameters": []
      },
      "transition": true,
      "doc": "An array of [latitude, longitude, altitude] position of the location indicator."
  },
  "accuracy-radius": {
      "type": "number",
      "units": "meters",
      "default": 0,
      "property-type": "data-constant",
      "expression": {
          "interpolated": true,
          "parameters": [
              "zoom"
          ]
      },
      "transition": true,
      "doc": "The accuracy, in meters, of the position source used to retrieve the position of the location indicator."
  },
  "top-image-size": {
      "type": "number",
      "units": "factor of the original icon size",
      "property-type": "data-constant",
      "default": 1,
      "expression": {
          "interpolated": true,
          "parameters": [
              "zoom"
          ]
      },
      "transition": true,
      "doc": "The size of the top image, as a scale factor applied to the size of the specified image."
  },
  "bearing-image-size": {
      "type": "number",
      "units": "factor of the original icon size",
      "property-type": "data-constant",
      "default": 1,
      "expression": {
          "interpolated": true,
          "parameters": [
              "zoom"
          ]
      },
      "transition": true,
      "doc": "The size of the bearing image, as a scale factor applied to the size of the specified image."
  },
  "shadow-image-size": {
      "type": "number",
      "units": "factor of the original icon size",
      "property-type": "data-constant",
      "default": 1,
      "expression": {
          "interpolated": true,
          "parameters": [
              "zoom"
          ]
      },
      "transition": true,
      "doc": "The size of the shadow image, as a scale factor applied to the size of the specified image."
  },
  "accuracy-radius-color": {
      "type": "color",
      "property-type": "data-constant",
      "default": "#ffffff",
      "expression": {
          "interpolated": true,
          "parameters": [
              "zoom"
          ]
      },
      "transition": true,
      "doc": "The color for drawing the accuracy radius, as a circle. To adjust transparency, set the alpha component of the color accordingly."

  },
  "accuracy-radius-border-color": {
      "type": "color",
      "property-type": "data-constant",
      "default": "#ffffff",
      "expression": {
          "interpolated": true,
          "parameters": [
              "zoom"
          ]
      },
      "transition": true,
      "doc": "The color for drawing the accuracy radius border. To adjust transparency, set the alpha component of the color accordingly."
  }
};

// internal use
modifiedReferenceSpec["layout_symbol"]["symbol-screen-space"] = {
    "type": "boolean",
    "default": false,
    "property-type": "data-constant",
    "doc": "Internal use only"
};

export default modifiedReferenceSpec;
